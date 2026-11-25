// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * The RPMI TEE service group, served by the firmware. EXPERIMENTAL: the
 * group is RPMI 2.0's, which is not ratified; what is here follows the
 * revision under review (the one a trusted OS written for it expects),
 * and changes with it.
 *
 * The group calls the firmware "the framework", and what it has between
 * are endpoints: an operating system (an REE) and a trusted execution
 * environment (a TEE), each a domain here (<domain.h>) with a TEE channel
 * of its own, "riscv,rpmi-mpxy-tee" with "riscv,domain"; the domain's
 * endpoint id is its index plus one. With "riscv,tee-endpoint" the domain
 * is a TEE, as the probes report; "riscv,tee-services" lists the services
 * (16-byte UUIDs) it implements, for TEE_PROBE_SERVICE and for TEE_CALL to
 * check against. A TEE channel that is a bridge's source
 * ("riscv,rpmi-mpxy-reqfwd-tee" under "riscv,rpmi-mpxy-reqfwd-bridge")
 * takes its TEE_CALLs to the bridge's domain with the hart, like a bridged
 * MM channel does; any other target gets them through its queue.
 *
 * TEE_CALL is forwarded as the RPMI message it is, header and all, and the
 * target's completion is the caller's answer, STATUS first. The probes
 * are answered from what the tree said and from what is going on.
 */

#include <core/hart.h>
#include <core/pmp.h>
#include <domain.h>
#include <driver.h>
#include <libfdt.h>
#include <log.h>
#include <reqfwd.h>
#include <rpmi.h>
#include <sbi/sbi.h>
#include <spinlock.h>
#include <string.h>
#include <util.h>

#include "mpxy_rpmi_fw.h"

#define TEE_UUID_SIZE 16
#define TEE_CALL_HDR 28 /* SENDER_ID, TARGET_ID, SERVICE[4], DATA_LEN */
/* A forwarded message, header first, in words. */
#define TEE_MSG_WORDS ((RPMI_MSG_HDR_SIZE + CONFIG_MPXY_MSG_MAX_LEN) / 4)

struct tee_endpoint {
	struct fw_channel *c;
	bool tee;
	unsigned int nr_services;
	uint8_t services[CONFIG_MPXY_RPMI_TEE_MAX_SERVICES][TEE_UUID_SIZE];
};

static struct tee_endpoint endpoints[CONFIG_MPXY_RPMI_FW_MAX_CHANNELS];
static unsigned int nr_endpoints;

static uint32_t endpoint_id(const struct tee_endpoint *e)
{
	return e->c->owner->index + 1;
}

static struct tee_endpoint *endpoint_by_id(uint32_t id)
{
	for (unsigned int i = 0; i < nr_endpoints; i++)
		if (endpoint_id(&endpoints[i]) == id)
			return &endpoints[i];
	return NULL;
}

/* The endpoint a channel belongs to: a domain's channels share it. */
static struct tee_endpoint *endpoint_of(const struct fw_channel *c)
{
	return endpoint_by_id(c->owner->index + 1);
}

static bool endpoint_implements(const struct tee_endpoint *e,
				const void *uuid)
{
	for (unsigned int i = 0; i < e->nr_services; i++)
		if (!memcmp(e->services[i], uuid, TEE_UUID_SIZE))
			return true;
	return false;
}

/*
 * A paginated answer: of 'total' items of 'item' bytes, those from 'start'
 * that fit after 'hdr' bytes of answer in 'max'. Returns how many, and the
 * two counts the protocol wants.
 */
static unsigned int page_of(unsigned int total, unsigned int start,
			    unsigned long item, unsigned long hdr,
			    unsigned long max, uint32_t *returned,
			    uint32_t *remaining)
{
	unsigned int n = 0;

	if (start < total && max > hdr)
		n = (unsigned int)MIN((unsigned long)(total - start),
				      (max - hdr) / item);
	*returned = n;
	*remaining = total - start - n;
	return n;
}

static void buses_of_domain_down(uint32_t id);

/*
 * ---- memory parcels -------------------------------------------------------
 *
 * A parcel is memory of its creator's that other endpoints may use: blocks
 * of pages, receivers with the access each gets. A receiver accepts it,
 * block list and all, and from then on the memory is in its domain's
 * regions (<domain.h>, at run time) until it releases it; once every
 * receiver has, the creator reclaims it. Sharing only: the creator keeps
 * its access, a donation or a loan is refused. The receiver's and the
 * creator's view of the parcel are checked against each other on
 * acceptance, as the protocol has it.
 */

#define MAX_BLOCKS CONFIG_MPXY_RPMI_TEE_MAX_BLOCKS
#define MAX_RECEIVERS CONFIG_MPXY_RPMI_TEE_MAX_RECEIVERS
#define PARCEL_FINALIZE BIT(31)
#define PARCEL_OWNER_XFER BIT(30)
#define ACCEPT_ZERO BIT(31)
#define ACCEPT_GPA_HINT(flags) (((flags) >> 29) & 3)
#define ACCEPT_ALIGNMENT(flags) (((flags) >> 24) & 0x1f)
#define ACCEPT_NO_CHECK_OTHER BIT(19)
#define RELEASE_ZERO BIT(31)
#define RECLAIM_ZEROED BIT(31)

enum receiver_state { RX_GRANTED, RX_ACCEPTING, RX_ACCEPTED, RX_RELEASED };

struct tee_receiver {
	uint32_t id, access;
	enum receiver_state state;
	unsigned int next_block; /* RX_ACCEPTING: the next to hand out */
	bool zero; /* asked for the memory zeroed once it has released it */
};

struct tee_block {
	paddr_t base;
	uint32_t pages;
};

struct tee_parcel {
	bool used, finalized, zeroed;
	uint32_t nonce, creator, creator_access, total_pages;
	uint8_t label[16];
	unsigned int nr_blocks, nr_receivers;
	struct tee_block blocks[MAX_BLOCKS];
	struct tee_receiver receivers[MAX_RECEIVERS];
};

static struct tee_parcel parcels[CONFIG_MPXY_RPMI_TEE_MAX_PARCELS];
/* The table; never held across a region change, which waits on harts. */
static unsigned long parcels_lock = SPINLOCK_UNLOCK;

static uint32_t parcel_id(const struct tee_parcel *p)
{
	return (uint32_t)(p - parcels) + 1;
}

static struct tee_parcel *parcel_by_id(uint32_t id)
{
	return id && id <= ARRAY_SIZE(parcels) && parcels[id - 1].used ?
		       &parcels[id - 1] :
		       NULL;
}

static struct tee_receiver *receiver_of(struct tee_parcel *p, uint32_t id)
{
	for (unsigned int i = 0; i < p->nr_receivers; i++)
		if (p->receivers[i].id == id)
			return &p->receivers[i];
	return NULL;
}

/* The regions a receiver has of a parcel go by this tag. */
static unsigned int region_tag(const struct tee_parcel *p,
			       const struct tee_receiver *r)
{
	return parcel_id(p) * (MAX_RECEIVERS + 1) +
	       (unsigned int)(r - p->receivers) + 1;
}

static bool access_valid(uint32_t access)
{
	return !(access & ~(RPMI_TEE_ACCESS_READ | RPMI_TEE_ACCESS_WRITE |
			    RPMI_TEE_ACCESS_EXEC));
}

/* The protocol's access bits as a domain's S/U-mode permissions. */
static unsigned int access_perm(uint32_t access)
{
	return (access & RPMI_TEE_ACCESS_READ ? DOMAIN_PERM_SU_R : 0) |
	       (access & RPMI_TEE_ACCESS_WRITE ? DOMAIN_PERM_SU_W : 0) |
	       (access & RPMI_TEE_ACCESS_EXEC ? DOMAIN_PERM_SU_X : 0);
}

static paddr_size_t block_size(const struct tee_block *b)
{
	return (paddr_size_t)b->pages << RPMI_TEE_PAGE_SHIFT;
}

/* (BLOCK_LOW, BLOCK_HIGH) -> a block; false when it is no address here. */
static bool block_decode(const uint32_t *w, struct tee_block *b)
{
	uint64_t base = RPMI_TEE_BLOCK_BASE(w[0], w[1]);

	b->pages = RPMI_TEE_BLOCK_PAGES(w[0]);
	b->base = (paddr_t)base;
	return b->base == base && b->base + block_size(b) > b->base;
}

static void block_encode(const struct tee_block *b, uint32_t *w)
{
	w[0] = (uint32_t)b->base | (b->pages - 1);
	w[1] = high32_from_64(b->base);
}

/*
 * Blocks the creator may share with 'access': memory it has that way, and
 * not the firmware's. 'n' blocks from 'w'; false when any is not.
 */
static bool blocks_ok(const struct domain *creator, const uint32_t *w,
		      unsigned int n, uint32_t access, struct tee_block *out)
{
	for (unsigned int i = 0; i < n; i++) {
		if (!block_decode(&w[2 * i], &out[i]) ||
		    !domain_range_ok(creator, out[i].base, block_size(&out[i]),
				     access_perm(access)) ||
		    !firmware_range_clear(out[i].base, block_size(&out[i])))
			return false;
	}
	return true;
}

/* The access every receiver and the creator keep: what the blocks need. */
static uint32_t parcel_access_union(const struct tee_parcel *p)
{
	uint32_t access = p->creator_access;

	for (unsigned int i = 0; i < p->nr_receivers; i++)
		access |= p->receivers[i].access;
	return access;
}

/* The receiver's domain gets the blocks; -1 and nothing when it cannot. */
static int parcel_grant(const struct tee_parcel *p, struct tee_receiver *r)
{
	struct domain *dom = domain_by_index(r->id - 1);
	unsigned int tag = region_tag(p, r), perm = access_perm(r->access);

	for (unsigned int i = 0; i < p->nr_blocks; i++) {
		const struct tee_block *b = &p->blocks[i];

		if (domain_region_add(dom, b->base, block_size(b), perm, tag)) {
			domain_region_remove(dom, tag);
			return -1;
		}
	}
	return 0;
}

static void parcel_revoke(const struct tee_parcel *p,
			  const struct tee_receiver *r)
{
	domain_region_remove(domain_by_index(r->id - 1), region_tag(p, r));
}

/* As asked: once nobody reads it any more, before the creator has it back. */
static void parcel_zero(struct tee_parcel *p)
{
	for (unsigned int i = 0; i < p->nr_blocks; i++) {
		const struct tee_block *b = &p->blocks[i];
		void *mem = smode_access_begin(b->base, block_size(b));

		memset(mem, 0, block_size(b));
		smode_access_end();
	}
	p->zeroed = true;
}

/* A receiver's blocks, 'start' on, into 'buf' after 'hdr' words. */
static unsigned int blocks_page(const struct tee_parcel *p, unsigned int start,
				unsigned long hdr, unsigned long resp_max,
				uint32_t *returned, uint32_t *remaining,
				uint32_t *buf)
{
	unsigned int n = page_of(p->nr_blocks, start, 8, 4 * hdr, resp_max,
				 returned, remaining);

	for (unsigned int i = 0; i < n; i++)
		block_encode(&p->blocks[start + i], &buf[hdr + 2 * i]);
	return n;
}

/*
 * (CREATOR_INFO[2], FLAGS, NONCE, LABEL[4], RECEIVER_CNT, BLOCK_CNT,
 * RECEIVER_INFO[2N], BLOCK[2M]) -> (STATUS, MEM_PARCEL_ID)
 */
static long parcel_create(const struct tee_endpoint *self, uint32_t *buf,
			  unsigned long len, unsigned long *resp_len)
{
	struct tee_parcel draft = { .used = true };
	struct tee_parcel *p = NULL;
	const uint32_t *rx = NULL, *blocks = NULL;
	uint32_t flags = 0, n = 0, m = 0;

	if (len < 40)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	flags = buf[2];
	n = buf[8];
	m = buf[9];
	if (n < 1 || n > MAX_RECEIVERS || m > MAX_BLOCKS ||
	    len != 40 + 8 * (unsigned long)(n + m) ||
	    (!m && (flags & PARCEL_FINALIZE)) ||
	    (flags & ~(PARCEL_FINALIZE | PARCEL_OWNER_XFER)))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	/* A donation is a receiver owning the memory: not with PMP. */
	if (flags & PARCEL_OWNER_XFER)
		return fw_status_only(buf, resp_len, RPMI_ERR_NOT_SUPPORTED);
	/* The creator is the caller, no proxies here, and keeps its access. */
	if (buf[0] != endpoint_id(self) || !access_valid(buf[1]))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	draft.creator = buf[0];
	draft.creator_access = buf[1];
	draft.nonce = buf[3];
	memcpy(draft.label, &buf[4], sizeof(draft.label));
	rx = &buf[10];
	blocks = &buf[10 + 2 * n];
	for (unsigned int i = 0; i < n; i++) {
		struct tee_receiver *r = &draft.receivers[i];

		if (!endpoint_by_id(rx[2 * i]) || rx[2 * i] == draft.creator ||
		    !access_valid(rx[2 * i + 1]) || !rx[2 * i + 1])
			return fw_status_only(buf, resp_len,
					      RPMI_ERR_INVALID_PARAM);
		for (unsigned int j = 0; j < i; j++)
			if (draft.receivers[j].id == rx[2 * i])
				return fw_status_only(buf, resp_len,
						      RPMI_ERR_INVALID_PARAM);
		*r = (struct tee_receiver){ .id = rx[2 * i],
					    .access = rx[2 * i + 1] };
	}
	draft.nr_receivers = n;
	/* Memory the creator has the way it gives it, and keeps. */
	if (!blocks_ok(self->c->owner, blocks, m, parcel_access_union(&draft),
		       draft.blocks))
		return fw_status_only(buf, resp_len, RPMI_ERR_DENIED);
	draft.nr_blocks = m;
	for (unsigned int i = 0; i < m; i++)
		draft.total_pages += draft.blocks[i].pages;
	draft.finalized = flags & PARCEL_FINALIZE;

	spin_lock(&parcels_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(parcels) && !p; i++)
		if (!parcels[i].used)
			p = &parcels[i];
	if (p)
		*p = draft;
	spin_unlock(&parcels_lock);
	if (!p)
		return fw_status_only(buf, resp_len, RPMI_ERR_FAILED);
	buf[0] = RPMI_SUCCESS;
	buf[1] = parcel_id(p);
	*resp_len = 8;
	return SBI_SUCCESS;
}

/* (MEM_PARCEL_ID, FLAGS, BLOCK_CNT, BLOCK[2N]) -> (STATUS) */
static long parcel_append(const struct tee_endpoint *self, uint32_t *buf,
			  unsigned long len, unsigned long *resp_len)
{
	struct tee_block more[MAX_BLOCKS];
	struct tee_parcel *p = NULL;
	uint32_t flags = 0, n = 0;
	int rc = RPMI_SUCCESS;

	if (len < 12)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	flags = buf[1];
	n = buf[2];
	if (len != 12 + 8 * (unsigned long)n || n > MAX_BLOCKS ||
	    (flags & ~PARCEL_FINALIZE) || (!n && !(flags & PARCEL_FINALIZE)))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&parcels_lock);
	p = parcel_by_id(buf[0]);
	if (!p || p->creator != endpoint_id(self) || p->finalized ||
	    p->nr_blocks + n > MAX_BLOCKS)
		rc = RPMI_ERR_INVALID_PARAM;
	else if (!blocks_ok(self->c->owner, &buf[3], n,
			    parcel_access_union(p), more))
		rc = RPMI_ERR_DENIED;
	for (unsigned int i = 0; !rc && i < n; i++) {
		p->blocks[p->nr_blocks++] = more[i];
		p->total_pages += more[i].pages;
	}
	if (!rc)
		p->finalized = flags & PARCEL_FINALIZE;
	spin_unlock(&parcels_lock);
	return fw_status_only(buf, resp_len, rc);
}

/*
 * The other receivers as the acceptor knows them, against the parcel's:
 * (OTHER_INFO[2N]) must name every other receiver with its access.
 */
static bool others_match(const struct tee_parcel *p,
			 const struct tee_receiver *self, const uint32_t *w,
			 uint32_t n)
{
	if (n != p->nr_receivers - 1)
		return false;
	for (unsigned int i = 0; i < n; i++) {
		const struct tee_receiver *r = NULL;

		for (unsigned int j = 0; j < p->nr_receivers && !r; j++)
			if (&p->receivers[j] != self &&
			    p->receivers[j].id == w[2 * i])
				r = &p->receivers[j];
		if (!r || r->access != w[2 * i + 1])
			return false;
	}
	return true;
}

/*
 * The last block handed out: the receiver has the parcel, and its domain
 * the memory, or the acceptance failed and is undone.
 */
static int accept_finish(struct tee_parcel *p, struct tee_receiver *r)
{
	if (parcel_grant(p, r)) {
		spin_lock(&parcels_lock);
		r->state = RX_GRANTED;
		spin_unlock(&parcels_lock);
		return RPMI_ERR_FAILED;
	}
	spin_lock(&parcels_lock);
	r->state = RX_ACCEPTED;
	spin_unlock(&parcels_lock);
	return RPMI_SUCCESS;
}

/*
 * (MEM_PARCEL_ID, NONCE, ACCEPTOR_INFO[2], CREATOR_INFO[2], FLAGS,
 * ADDRESS_HIGH, ADDRESS_LOW, MAX_PAGES, OTHER_CNT, OTHER_INFO[2N]) ->
 * (STATUS, PAGE_CNT, RETURNED, REMAINING, BLOCK[2M])
 */
static long parcel_accept(const struct tee_endpoint *self, uint32_t *buf,
			  unsigned long len, unsigned long resp_max,
			  unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	struct tee_receiver *r = NULL;
	uint32_t flags = 0, others = 0, pages = 0;
	unsigned int n = 0;
	int rc = RPMI_SUCCESS;

	if (len < 44)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	flags = buf[6];
	others = buf[10];
	if (len != 44 + 8 * (unsigned long)others || others > MAX_RECEIVERS)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	/* Where the memory is to appear is where it is: no hints met. */
	if (ACCEPT_GPA_HINT(flags) || ACCEPT_ALIGNMENT(flags) || buf[7] ||
	    buf[8])
		return fw_status_only(buf, resp_len, RPMI_ERR_FAILED);
	if (flags & ~(ACCEPT_ZERO | ACCEPT_NO_CHECK_OTHER))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);

	spin_lock(&parcels_lock);
	p = parcel_by_id(buf[0]);
	r = p ? receiver_of(p, buf[2]) : NULL;
	if (!p || !p->finalized || p->nonce != buf[1] || !r ||
	    buf[2] != endpoint_id(self) || r->access != buf[3] ||
	    p->creator != buf[4] || p->creator_access != buf[5] ||
	    r->state != RX_GRANTED ||
	    (!(flags & ACCEPT_NO_CHECK_OTHER) &&
	     !others_match(p, r, &buf[11], others)) ||
	    p->total_pages > buf[9])
		rc = RPMI_ERR_INVALID_PARAM;
	else if ((flags & ACCEPT_ZERO) && !(r->access & RPMI_TEE_ACCESS_WRITE))
		rc = RPMI_ERR_DENIED;
	if (!rc) {
		r->zero = flags & ACCEPT_ZERO;
		r->state = RX_ACCEPTING;
		pages = p->total_pages;
		n = blocks_page(p, 0, 4, resp_max, &buf[2], &buf[3], buf);
		r->next_block = n;
	}
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	if (!buf[3])
		rc = accept_finish(p, r);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	buf[1] = pages;
	*resp_len = 16 + 8 * n;
	return SBI_SUCCESS;
}

/*
 * (MEM_PARCEL_ID, START_INDEX) -> (STATUS, RETURNED, REMAINING, BLOCK[2M]):
 * the blocks after the first answer; an error undoes the acceptance.
 */
static long parcel_accept_memory(const struct tee_endpoint *self, uint32_t *buf,
				 unsigned long len, unsigned long resp_max,
				 unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	struct tee_receiver *r = NULL;
	unsigned int n = 0;
	int rc = RPMI_SUCCESS;

	if (len != 8)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&parcels_lock);
	p = parcel_by_id(buf[0]);
	r = p ? receiver_of(p, endpoint_id(self)) : NULL;
	if (!r || r->state != RX_ACCEPTING) {
		rc = RPMI_ERR_INVALID_PARAM;
	} else if (buf[1] != r->next_block) {
		r->state = RX_GRANTED;
		rc = RPMI_ERR_INVALID_PARAM;
	} else {
		n = blocks_page(p, buf[1], 3, resp_max, &buf[1], &buf[2], buf);
		r->next_block += n;
	}
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	if (!buf[2])
		rc = accept_finish(p, r);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	*resp_len = 12 + 8 * n;
	return SBI_SUCCESS;
}

/* (MEM_PARCEL_ID, FLAGS, ENDPOINT_CNT, ENDPOINT_ID[N]) -> (STATUS) */
static long parcel_release(const struct tee_endpoint *self, uint32_t *buf,
			   unsigned long len, unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	struct tee_receiver *r = NULL;
	bool zero = false, had = false;
	int rc = RPMI_SUCCESS;

	if (len < 16 || buf[2] < 1 || len != 12 + 4 * (unsigned long)buf[2] ||
	    (buf[1] & ~RELEASE_ZERO))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	/* No proxies: the one endpoint to release for is the caller itself. */
	for (unsigned int i = 0; i < buf[2]; i++)
		if (buf[3 + i] != endpoint_id(self))
			return fw_status_only(buf, resp_len, RPMI_ERR_DENIED);
	spin_lock(&parcels_lock);
	p = parcel_by_id(buf[0]);
	r = p ? receiver_of(p, endpoint_id(self)) : NULL;
	if (!r || (r->state != RX_ACCEPTED && r->state != RX_ACCEPTING))
		rc = RPMI_ERR_INVALID_PARAM;
	else if ((buf[1] & RELEASE_ZERO) &&
		 !(r->access & RPMI_TEE_ACCESS_WRITE))
		rc = RPMI_ERR_DENIED;
	if (!rc) {
		had = r->state == RX_ACCEPTED;
		zero = (buf[1] & RELEASE_ZERO) || r->zero;
		r->state = RX_RELEASED;
	}
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	if (had)
		parcel_revoke(p, r);
	if (zero)
		parcel_zero(p);
	return fw_status_only(buf, resp_len, RPMI_SUCCESS);
}

/* (MEM_PARCEL_ID) -> (STATUS, FLAGS) */
static long parcel_reclaim(const struct tee_endpoint *self, uint32_t *buf,
			   unsigned long len, unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	bool zeroed = false;
	int rc = RPMI_SUCCESS;

	if (len != 4)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&parcels_lock);
	p = parcel_by_id(buf[0]);
	if (!p || p->creator != endpoint_id(self))
		rc = RPMI_ERR_INVALID_PARAM;
	for (unsigned int i = 0; !rc && i < p->nr_receivers; i++)
		if (p->receivers[i].state == RX_ACCEPTED ||
		    p->receivers[i].state == RX_ACCEPTING)
			rc = RPMI_ERR_DENIED;
	if (!rc) {
		zeroed = p->zeroed;
		p->used = false;
	}
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	buf[1] = zeroed ? RECLAIM_ZEROED : 0;
	*resp_len = 8;
	return SBI_SUCCESS;
}

/* Who may ask about a parcel: its creator, and its receivers. */
static struct tee_parcel *parcel_known_to(const struct tee_endpoint *self,
					  uint32_t id, int *rc)
{
	struct tee_parcel *p = parcel_by_id(id);

	if (!p)
		*rc = RPMI_ERR_INVALID_PARAM;
	else if (p->creator != endpoint_id(self) &&
		 !receiver_of(p, endpoint_id(self)))
		*rc = RPMI_ERR_DENIED;
	return *rc ? NULL : p;
}

/*
 * (MEM_PARCEL_ID, SENDER_ID) -> (STATUS, LABEL[4], ENDPOINT_CNT,
 * ENDPOINT_INFO[2N]): the creator first, as the owner.
 */
static long probe_parcel(const struct tee_endpoint *self, uint32_t *buf,
			 unsigned long len, unsigned long resp_max,
			 unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	int rc = RPMI_SUCCESS;

	if (len != 8 || buf[1] != endpoint_id(self))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&parcels_lock);
	p = parcel_known_to(self, buf[0], &rc);
	if (p && resp_max < 24 + 8 * (1 + p->nr_receivers))
		rc = RPMI_ERR_BAD_RANGE;
	if (p && !rc) {
		memcpy(&buf[1], p->label, sizeof(p->label));
		buf[5] = 1 + p->nr_receivers;
		buf[6] = p->creator;
		buf[7] = p->creator_access | RPMI_TEE_PARCEL_EP_OWNER;
		for (unsigned int i = 0; i < p->nr_receivers; i++) {
			const struct tee_receiver *r = &p->receivers[i];

			buf[8 + 2 * i] = r->id;
			buf[9 + 2 * i] = r->access |
					 (r->state == RX_ACCEPTED ?
						  RPMI_TEE_PARCEL_EP_ACCEPTED :
						  0);
		}
		*resp_len = 24 + 8 * (1 + p->nr_receivers);
	}
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	return SBI_SUCCESS;
}

/*
 * (MEM_PARCEL_ID, SENDER_ID, START_INDEX) -> (STATUS, RETURNED, REMAINING,
 * BLOCK[2N])
 */
static long probe_parcel_memory(const struct tee_endpoint *self, uint32_t *buf,
				unsigned long len, unsigned long resp_max,
				unsigned long *resp_len)
{
	struct tee_parcel *p = NULL;
	unsigned int n = 0;
	int rc = RPMI_SUCCESS;

	if (len != 12 || buf[1] != endpoint_id(self))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&parcels_lock);
	p = parcel_known_to(self, buf[0], &rc);
	if (p && buf[2] > p->nr_blocks)
		rc = RPMI_ERR_INVALID_PARAM;
	if (p && !rc)
		n = blocks_page(p, buf[2], 3, resp_max, &buf[1], &buf[2], buf);
	spin_unlock(&parcels_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	*resp_len = 12 + 8 * n;
	return SBI_SUCCESS;
}

/* The ids of the parcels 'e' created and still has: how many, into 'ids'. */
static unsigned int parcels_of(const struct tee_endpoint *e, uint32_t *ids)
{
	unsigned int n = 0;

	spin_lock(&parcels_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(parcels); i++)
		if (parcels[i].used && parcels[i].creator == endpoint_id(e))
			ids[n++] = parcel_id(&parcels[i]);
	spin_unlock(&parcels_lock);
	return n;
}

/*
 * A domain that stops takes nothing with it: what it had accepted is
 * released, what it had created is gone, as the lifecycle of the group
 * has it for an endpoint that shuts down.
 */
void mpxy_domain_stopped(unsigned int index)
{
	uint32_t id = index + 1;

	buses_of_domain_down(id);
	for (unsigned int i = 0; i < ARRAY_SIZE(parcels); i++) {
		struct tee_parcel *p = &parcels[i];
		bool mine = false;

		spin_lock(&parcels_lock);
		mine = p->used && p->creator == id;
		for (unsigned int j = 0; p->used && j < p->nr_receivers; j++) {
			struct tee_receiver *r = &p->receivers[j];
			bool had = r->state == RX_ACCEPTED;

			if (r->id != id && !mine)
				continue;
			if (r->state == RX_ACCEPTED || r->state == RX_ACCEPTING)
				r->state = RX_RELEASED;
			spin_unlock(&parcels_lock);
			if (had)
				parcel_revoke(p, r);
			spin_lock(&parcels_lock);
		}
		if (mine)
			p->used = false;
		spin_unlock(&parcels_lock);
	}
}

/*
 * ---- the signal bus -------------------------------------------------------
 *
 * Two endpoints can have a bus of signals between them, set up by one of
 * them (the sender) with the other's consent: the target is asked, as a
 * forwarded request, and only its yes makes the bus. The first
 * SENDER_SIGNALS of its BUS_WIDTH are the target's to raise and the
 * sender's to retrieve, the rest the other way round. A raised signal is
 * pending until retrieved; the side it is for hears of it the way it
 * hears of its TEE channel's notification events, by the MSI it set up
 * through the channel's attributes or by the channel's SSE event, which
 * is where this firmware departs from the group's "system MSI index":
 * TEE_PROBE_FEATURES says System MSI, and names no index.
 */

#define MAX_BUSES CONFIG_MPXY_RPMI_TEE_MAX_BUSES
#define BUS_WIDTH_MAX 64
#define SIGNAL_MORE_AVAILABLE BIT(31)

struct tee_bus {
	bool used, tearing_down;
	uint32_t sender, target, width, sender_signals;
	/* raised, not retrieved yet: a bit per signal, for each side */
	uint64_t for_sender, for_target;
};

static struct tee_bus buses[CONFIG_MPXY_RPMI_TEE_MAX_BUSES];
static unsigned long buses_lock = SPINLOCK_UNLOCK;

static struct tee_bus *bus_between(uint32_t a, uint32_t b)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(buses); i++) {
		struct tee_bus *bus = &buses[i];

		if (bus->used && ((bus->sender == a && bus->target == b) ||
				  (bus->sender == b && bus->target == a)))
			return bus;
	}
	return NULL;
}

/*
 * A setup or teardown is the target's to agree to: the request goes to it
 * as it came, and its status comes back; anything but SUCCESS or DENIED
 * from the target is a malfunction, IO here.
 */
static int bus_ask_target(struct fw_channel *c, const struct tee_endpoint *to,
			  uint8_t service, const uint32_t *req,
			  unsigned long len, uint32_t *buf, bool *deferred)
{
	struct {
		struct rpmi_hdr hdr;
		uint32_t data[4];
	} fwd;
	unsigned long got = 0;
	int rc = 0;

	fwd.hdr = (struct rpmi_hdr){
		.group = RPMI_GROUP_TEE,
		.service = service,
		.flags = RPMI_MSG_NORMAL_REQUEST,
		.datalen = (uint16_t)len,
		.token = fw_token(c),
	};
	memcpy(fwd.data, req, len);
	rc = fw_forward(c, to->c->owner->index, &fwd, RPMI_MSG_HDR_SIZE + len,
			false, 0, buf, 4, &got);
	*deferred = !rc && !got;
	if (rc || *deferred)
		return rc;
	rc = (int32_t)buf[0];
	return rc == RPMI_SUCCESS || rc == RPMI_ERR_DENIED ? rc : RPMI_ERR_IO;
}

/* Whose side of bus 'bus' endpoint 'id' is, and the signals it may raise. */
static void bus_range(const struct tee_bus *bus, uint32_t id, uint32_t *first,
		      uint32_t *count, uint64_t **pending_for_other)
{
	if (id == bus->sender) {
		*first = bus->sender_signals;
		*count = bus->width - bus->sender_signals;
		*pending_for_other = (uint64_t *)&bus->for_target;
	} else {
		*first = 0;
		*count = bus->sender_signals;
		*pending_for_other = (uint64_t *)&bus->for_sender;
	}
}

/* Signals pending for the sender or the target of 'bus'. */
static uint64_t *bus_pending_for(struct tee_bus *bus, uint32_t id)
{
	return id == bus->sender ? &bus->for_sender : &bus->for_target;
}

/*
 * (SENDER_ID, TARGET_ID, BUS_WIDTH, SENDER_SIGNALS) -> (STATUS): the
 * target's answer where the framework has none of its own.
 */
static long signal_bus_setup(struct fw_channel *c,
			     const struct tee_endpoint *self, uint32_t *buf,
			     unsigned long len, unsigned long *resp_len)
{
	const struct tee_endpoint *target = NULL;
	struct tee_bus *bus = NULL;
	uint32_t req[4];
	bool deferred = false;
	int rc = 0;

	if (len != 16)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	target = endpoint_by_id(buf[1]);
	/* Between an REE and a TEE, the REE sets the bus up. */
	if (buf[0] != endpoint_id(self) || !target || target == self ||
	    (self->tee && !target->tee))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	if (!buf[2] || buf[2] > BUS_WIDTH_MAX || buf[3] > buf[2])
		return fw_status_only(buf, resp_len, RPMI_ERR_BAD_RANGE);
	spin_lock(&buses_lock);
	if (bus_between(buf[0], buf[1]))
		rc = RPMI_ERR_ALREADY;
	spin_unlock(&buses_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	memcpy(req, buf, sizeof(req));
	rc = bus_ask_target(c, target, RPMI_TEE_SIGNAL_BUS_SETUP, req, 16, buf,
			    &deferred);
	if (deferred) {
		/*
		 * The hart went to the target with the question and comes
		 * back with the answer; the bus is made when it does
		 * (tee_bus_answered()).
		 */
		*resp_len = 0;
		return SBI_SUCCESS;
	}
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	spin_lock(&buses_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(buses) && !bus; i++)
		if (!buses[i].used)
			bus = &buses[i];
	if (bus)
		*bus = (struct tee_bus){ .used = true,
					 .sender = req[0],
					 .target = req[1],
					 .width = req[2],
					 .sender_signals = req[3] };
	spin_unlock(&buses_lock);
	return fw_status_only(buf, resp_len,
			      bus ? RPMI_SUCCESS : RPMI_ERR_FAILED);
}

/* (SENDER_ID, TARGET_ID) -> (STATUS) */
static long signal_bus_teardown(struct fw_channel *c,
				const struct tee_endpoint *self, uint32_t *buf,
				unsigned long len, unsigned long *resp_len)
{
	const struct tee_endpoint *target = NULL;
	struct tee_bus *bus = NULL;
	uint32_t req[2];
	bool deferred = false;
	int rc = 0;

	if (len != 8)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	target = endpoint_by_id(buf[1]);
	if (buf[0] != endpoint_id(self) || !target || target == self ||
	    (self->tee && !target->tee))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&buses_lock);
	bus = bus_between(buf[0], buf[1]);
	if (!bus)
		rc = RPMI_ERR_ALREADY;
	else
		bus->tearing_down = true;
	spin_unlock(&buses_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	memcpy(req, buf, sizeof(req));
	rc = bus_ask_target(c, target, RPMI_TEE_SIGNAL_BUS_TEARDOWN, req, 8,
			    buf, &deferred);
	if (deferred) {
		*resp_len = 0;
		return SBI_SUCCESS;
	}
	/* Told or not, the bus is down: pending signals are lost. */
	spin_lock(&buses_lock);
	bus->used = false;
	spin_unlock(&buses_lock);
	return fw_status_only(buf, resp_len, rc ? rc : RPMI_SUCCESS);
}

/* (TARGET_ID, SIGNAL_LEN, SIGNAL[N]) -> (STATUS) */
static long signal_raise(const struct tee_endpoint *self, uint32_t *buf,
			 unsigned long len, unsigned long *resp_len)
{
	const struct tee_endpoint *target = NULL;
	struct tee_bus *bus = NULL;
	uint64_t *pending = NULL, raised = 0;
	uint32_t first = 0, count = 0;
	int rc = RPMI_SUCCESS;

	if (len < 12 || !buf[1] || len != 8 + 4 * (unsigned long)buf[1])
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	spin_lock(&buses_lock);
	bus = bus_between(endpoint_id(self), buf[0]);
	if (!bus) {
		rc = RPMI_ERR_INVALID_PARAM;
	} else if (bus->tearing_down) {
		rc = RPMI_ERR_DENIED;
	} else {
		bus_range(bus, endpoint_id(self), &first, &count, &pending);
		for (unsigned int i = 0; i < buf[1]; i++) {
			if (buf[2 + i] < first || buf[2 + i] >= first + count)
				rc = RPMI_ERR_INVALID_PARAM;
			else
				raised |= BIT64(buf[2 + i]);
		}
		if (!rc) {
			*pending |= raised;
			target = endpoint_by_id(buf[0]);
		}
	}
	spin_unlock(&buses_lock);
	/* The other side hears of it as of its channel's events. */
	if (target)
		mpxy_channel_events_due(&target->c->ch);
	return fw_status_only(buf, resp_len, rc);
}

/*
 * () -> (STATUS, FLAGS, TARGET_ID, SIGNAL_LEN, SIGNAL[N]): the pending
 * signals of one bus, as many as fit; MORE_AVAILABLE when any remain, on
 * this bus or another.
 */
static long signal_retrieve(const struct tee_endpoint *self, uint32_t *buf,
			    unsigned long len, unsigned long resp_max,
			    unsigned long *resp_len)
{
	uint32_t id = endpoint_id(self), n = 0, max = 0;
	bool more = false;
	int rc = RPMI_ERR_NO_DATA;

	if (len)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	max = resp_max > 16 ? (uint32_t)((resp_max - 16) / 4) : 0;
	spin_lock(&buses_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(buses); i++) {
		struct tee_bus *bus = &buses[i];
		uint64_t *pending = NULL;

		if (!bus->used || (bus->sender != id && bus->target != id))
			continue;
		pending = bus_pending_for(bus, id);
		if (!*pending)
			continue;
		if (rc == RPMI_SUCCESS) {
			more = true;
			break;
		}
		rc = RPMI_SUCCESS;
		buf[2] = bus->sender == id ? bus->target : bus->sender;
		for (uint32_t s = 0; s < bus->width && *pending; s++) {
			if (!(*pending & BIT64(s)))
				continue;
			if (n == max) {
				more = true;
				break;
			}
			buf[4 + n++] = s;
			*pending &= ~BIT64(s);
		}
	}
	spin_unlock(&buses_lock);
	if (rc)
		return fw_status_only(buf, resp_len, rc);
	buf[0] = RPMI_SUCCESS;
	buf[1] = more ? SIGNAL_MORE_AVAILABLE : 0;
	buf[3] = n;
	*resp_len = 16 + 4 * n;
	return SBI_SUCCESS;
}

/*
 * The answer to a setup or teardown that went with the hart, now that it
 * is back: what mpxy_context_resumed() hands the caller is the target's
 * status, and the bus is made or unmade by it here.
 */
void tee_bus_answered(const struct fw_channel *c, uint32_t service,
		      const uint32_t *req, int status)
{
	const struct tee_endpoint *self = endpoint_of(c);
	struct tee_bus *bus = NULL;

	if (!self)
		return;
	spin_lock(&buses_lock);
	if (service == RPMI_TEE_SIGNAL_BUS_SETUP && status == RPMI_SUCCESS &&
	    !bus_between(req[0], req[1])) {
		for (unsigned int i = 0; i < ARRAY_SIZE(buses) && !bus; i++)
			if (!buses[i].used)
				bus = &buses[i];
		if (bus)
			*bus = (struct tee_bus){ .used = true,
						 .sender = req[0],
						 .target = req[1],
						 .width = req[2],
						 .sender_signals = req[3] };
	} else if (service == RPMI_TEE_SIGNAL_BUS_TEARDOWN) {
		bus = bus_between(req[0], req[1]);
		if (bus)
			bus->used = false;
	}
	spin_unlock(&buses_lock);
}

/* A stopped domain's buses go down, pending signals and all. */
static void buses_of_domain_down(uint32_t id)
{
	spin_lock(&buses_lock);
	for (unsigned int i = 0; i < ARRAY_SIZE(buses); i++)
		if (buses[i].used &&
		    (buses[i].sender == id || buses[i].target == id))
			buses[i].used = false;
	spin_unlock(&buses_lock);
}

/*
 * ---- the probes -----------------------------------------------------------
 */

static long probe_features(uint32_t *buf, unsigned long len,
			   unsigned long *resp_len)
{
	uint32_t value = 0;

	if (len != 4)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	switch (buf[0]) {
	case RPMI_TEE_FEATURE_MEMORY_DONATE:
	case RPMI_TEE_FEATURE_MEMORY_LEND:
		value = RPMI_TEE_MEMORY_UNSUPPORTED;
		break;
	case RPMI_TEE_FEATURE_MEMORY_SHARE:
		value = RPMI_TEE_MEMORY_FULL;
		break;
	case RPMI_TEE_FEATURE_SIGNAL_BUS:
		/* By the channel's own indication; no system MSI to name. */
		value = RPMI_TEE_SIGNAL_SYSTEM_MSI |
			(BUS_WIDTH_MAX << RPMI_TEE_SIGNAL_WIDTH_SHIFT);
		break;
	default:
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	}
	buf[0] = RPMI_SUCCESS;
	buf[1] = value;
	*resp_len = 8;
	return SBI_SUCCESS;
}

/* (START_INDEX) -> (STATUS, REMAINING, RETURNED, ENDPOINT_INFO[]) */
static long probe_system(uint32_t *buf, unsigned long len,
			 unsigned long resp_max, unsigned long *resp_len)
{
	unsigned int n = 0;

	if (len != 4)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	if (buf[0] > nr_endpoints)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	n = page_of(nr_endpoints, buf[0], 8, 12, resp_max, &buf[2], &buf[1]);
	for (unsigned int i = 0; i < n; i++) {
		const struct tee_endpoint *e = &endpoints[buf[0] + i];

		buf[3 + 2 * i] = endpoint_id(e);
		buf[4 + 2 * i] = RPMI_TEE_EP_PHYSICAL |
				 (e->tee ? RPMI_TEE_EP_TEE : 0);
	}
	buf[0] = RPMI_SUCCESS;
	*resp_len = 12 + 8 * n;
	return SBI_SUCCESS;
}

/*
 * (ENDPOINT_ID, DATA_ID, START_INDEX) -> (STATUS, REMAINING, RETURNED,
 * DATA[]): a byte array, a piece at a time.
 */
static long probe_endpoint(const struct tee_endpoint *self, uint32_t *buf,
			   unsigned long len, unsigned long resp_max,
			   unsigned long *resp_len)
{
	const struct tee_endpoint *e = NULL;
	const uint8_t *data = NULL;
	uint32_t ids[ARRAY_SIZE(parcels)];
	unsigned int total = 0, n = 0, start = 0;

	if (len != 12)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	e = endpoint_by_id(buf[0]);
	if (!e)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	switch (buf[1]) {
	case RPMI_TEE_EP_DATA_NAME:
		data = (const uint8_t *)e->c->owner->name;
		total = (unsigned int)strlen(e->c->owner->name);
		break;
	case RPMI_TEE_EP_DATA_SERVICES:
		data = e->services[0];
		total = e->nr_services * TEE_UUID_SIZE;
		break;
	case RPMI_TEE_EP_DATA_PROXY:
		/* A physical endpoint has none. */
		return fw_status_only(buf, resp_len, RPMI_ERR_NO_DATA);
	case RPMI_TEE_EP_DATA_MEM_PARCELS:
		/* Its own: told to itself, and empty to anybody else. */
		data = (const uint8_t *)ids;
		if (e == self)
			total = 4 * parcels_of(e, ids);
		break;
	case RPMI_TEE_EP_DATA_PROXIED:
	case RPMI_TEE_EP_DATA_METADATA:
		/* Nothing is proxied, nothing is said. */
		break;
	default:
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	}
	if (buf[2] > total)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	start = buf[2];
	n = page_of(total, start, 1, 12, resp_max, &buf[2], &buf[1]);
	if (n)
		memcpy(&buf[3], data + start, n);
	buf[0] = RPMI_SUCCESS;
	*resp_len = 12 + ROUNDUP2(n, 4);
	return SBI_SUCCESS;
}

/* (SERVICE[4], START_INDEX) -> (STATUS, RETURNED, REMAINING, ENDPOINT_ID[]) */
static long probe_service(uint32_t *buf, unsigned long len,
			  unsigned long resp_max, unsigned long *resp_len)
{
	uint32_t ids[ARRAY_SIZE(endpoints)], start = 0;
	unsigned int total = 0, n = 0;

	if (len != 20)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	for (unsigned int i = 0; i < nr_endpoints; i++)
		if (endpoint_implements(&endpoints[i], buf))
			ids[total++] = endpoint_id(&endpoints[i]);
	start = buf[4];
	if (!total)
		return fw_status_only(buf, resp_len, RPMI_ERR_NO_DATA);
	if (start > total)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	n = page_of(total, start, 4, 12, resp_max, &buf[1], &buf[2]);
	memcpy(&buf[3], &ids[start], 4 * n);
	buf[0] = RPMI_SUCCESS;
	*resp_len = 12 + 4 * n;
	return SBI_SUCCESS;
}

/*
 * (SENDER_ID, TARGET_ID, SERVICE[4], DATA_LEN, DATA[]) -> what the target
 * completes the forwarded message with: (STATUS, SERVICE_RSP_LEN,
 * SERVICE_RSP[]).
 */
static long tee_call(struct fw_channel *c, const struct tee_endpoint *self,
		     uint32_t *buf, unsigned long len, unsigned long resp_max,
		     unsigned long *resp_len)
{
	/* In the firmware's memory, not the caller's: the queue's rule. */
	struct {
		struct rpmi_hdr hdr;
		uint32_t data[TEE_MSG_WORDS];
	} fwd;
	const struct tee_endpoint *target = NULL;
	unsigned long got = 0;
	int rc = 0;

	if (len < TEE_CALL_HDR || buf[6] > len - TEE_CALL_HDR ||
	    len > sizeof(fwd.data))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	target = endpoint_by_id(buf[1]);
	if (buf[0] != endpoint_id(self) || !target || target == self ||
	    (target->nr_services && !endpoint_implements(target, &buf[2])))
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);

	fwd.hdr = (struct rpmi_hdr){
		.group = RPMI_GROUP_TEE,
		.service = RPMI_TEE_CALL,
		.flags = RPMI_MSG_NORMAL_REQUEST,
		.datalen = (uint16_t)len,
		.token = fw_token(c),
	};
	memcpy(fwd.data, buf, len);
	rc = fw_forward(c, target->c->owner->index, &fwd,
			RPMI_MSG_HDR_SIZE + len, false, 0, buf, resp_max, &got);
	switch (rc) {
	case RPMI_SUCCESS:
		*resp_len = got;
		return SBI_SUCCESS;
	case RPMI_ERR_NOT_SUPPORTED:
		/* A target that takes no requests is no target. */
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	case RPMI_ERR_BUSY:
		return fw_status_only(buf, resp_len, RPMI_ERR_BUSY);
	default:
		/* Timed out, refused, cut short: the target aborted. */
		return fw_status_only(buf, resp_len, RPMI_ERR_IO);
	}
}

long tee_service(struct fw_channel *c, uint32_t service, uint32_t *buf,
		 unsigned long len, unsigned long resp_max,
		 unsigned long *resp_len)
{
	const struct tee_endpoint *self = endpoint_of(c);

	if (!self)
		return SBI_ERR_FAILED;
	switch (service) {
	case RPMI_SERVICE_ENABLE_NOTIFICATION:
		/* The group has no events. */
		return fw_enable_notification(c, buf, len, resp_len, 0);
	case RPMI_TEE_PROBE_FEATURES:
		return probe_features(buf, len, resp_len);
	case RPMI_TEE_PROBE_SYSTEM:
		return probe_system(buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_SELF:
		if (len)
			return fw_status_only(buf, resp_len,
					      RPMI_ERR_INVALID_PARAM);
		buf[0] = RPMI_SUCCESS;
		buf[1] = endpoint_id(self);
		*resp_len = 8;
		return SBI_SUCCESS;
	case RPMI_TEE_PROBE_ENDPOINT:
		return probe_endpoint(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_SERVICE:
		return probe_service(buf, len, resp_max, resp_len);
	case RPMI_TEE_CALL:
		return tee_call(c, self, buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_MEMORY_PARCEL:
		return probe_parcel(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_MEMORY_PARCEL_MEMORY:
		return probe_parcel_memory(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_CREATE:
		return parcel_create(self, buf, len, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_APPEND:
		return parcel_append(self, buf, len, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_ACCEPT:
		return parcel_accept(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_ACCEPT_MEMORY:
		return parcel_accept_memory(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_RELEASE:
		return parcel_release(self, buf, len, resp_len);
	case RPMI_TEE_MEMORY_PARCEL_RECLAIM:
		return parcel_reclaim(self, buf, len, resp_len);
	case RPMI_TEE_SIGNAL_BUS_SETUP:
		return signal_bus_setup(c, self, buf, len, resp_len);
	case RPMI_TEE_SIGNAL_BUS_TEARDOWN:
		return signal_bus_teardown(c, self, buf, len, resp_len);
	case RPMI_TEE_SIGNAL_RAISE:
		return signal_raise(self, buf, len, resp_len);
	case RPMI_TEE_SIGNAL_RETRIEVE:
		return signal_retrieve(self, buf, len, resp_max, resp_len);
	case RPMI_TEE_REGISTER_FOR_LIFECYCLE_INFO:
		/* Optional, and not here; said as the specification says. */
		return fw_status_only(buf, resp_len, RPMI_ERR_NOT_SUPPORTED);
	default:
		return SBI_ERR_NOT_SUPPORTED;
	}
}

int tee_channel_add(const void *fdt, int node, struct fw_channel *bridge)
{
	struct fw_channel *c = fw_channel_new(fdt, node, RPMI_GROUP_TEE);
	struct tee_endpoint *e = NULL;
	const uint8_t *uuids = NULL;
	int len = 0;

	if (!c || nr_endpoints == ARRAY_SIZE(endpoints))
		return -1;
	/* One endpoint per domain: its TEE channels are the same endpoint. */
	e = endpoint_by_id(c->owner->index + 1);
	if (!e) {
		e = &endpoints[nr_endpoints];
		*e = (struct tee_endpoint){ .c = c };
	}
	e->tee = e->tee || fdt_getprop(fdt, node, "riscv,tee-endpoint", NULL);
	uuids = fdt_getprop(fdt, node, "riscv,tee-services", &len);
	for (int i = 0; uuids && i + TEE_UUID_SIZE <= len &&
	     e->nr_services < CONFIG_MPXY_RPMI_TEE_MAX_SERVICES;
	     i += TEE_UUID_SIZE)
		memcpy(e->services[e->nr_services++], uuids + i, TEE_UUID_SIZE);
	/* Signals are announced like events, of which it has none to fetch. */
	c->ch.capability |= MPXY_CAP_GET_NOTIFICATIONS;
	if (fw_channel_commit(c, bridge))
		return -1;
	if (e == &endpoints[nr_endpoints])
		nr_endpoints++;
	pr_info("mpxy: channel %x, TEE group of domain %s (endpoint %u%s)%s\n",
		c->ch.id, c->owner->name, endpoint_id(e),
		e->tee ? ", a TEE" : "", bridge ? ", bridged" : "");
	return 0;
}

static int tee_probe(const void *fdt, int node)
{
	return node < 0 ? 0 : tee_channel_add(fdt, node, NULL);
}

static const char *const tee_compatible[] = { "riscv,rpmi-mpxy-tee", NULL };

DRIVER_DEFINE(mpxy_rpmi_tee) = {
	.name = "mpxy-rpmi-tee",
	.compatible = tee_compatible,
	.stage = DRIVER_STAGE_LATE,
	.mmode_only = true,
	.probe = tee_probe,
};
