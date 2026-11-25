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

#include <domain.h>
#include <driver.h>
#include <libfdt.h>
#include <log.h>
#include <reqfwd.h>
#include <rpmi.h>
#include <sbi/sbi.h>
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

static long probe_features(uint32_t *buf, unsigned long len,
			   unsigned long *resp_len)
{
	uint32_t value = 0;

	if (len != 4)
		return fw_status_only(buf, resp_len, RPMI_ERR_INVALID_PARAM);
	switch (buf[0]) {
	case RPMI_TEE_FEATURE_MEMORY_DONATE:
	case RPMI_TEE_FEATURE_MEMORY_LEND:
	case RPMI_TEE_FEATURE_MEMORY_SHARE:
		value = RPMI_TEE_MEMORY_UNSUPPORTED;
		break;
	case RPMI_TEE_FEATURE_SIGNAL_BUS:
		value = RPMI_TEE_SIGNAL_NONE;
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
static long probe_endpoint(uint32_t *buf, unsigned long len,
			   unsigned long resp_max, unsigned long *resp_len)
{
	const struct tee_endpoint *e = NULL;
	const uint8_t *data = NULL;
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
	case RPMI_TEE_EP_DATA_PROXIED:
	case RPMI_TEE_EP_DATA_METADATA:
	case RPMI_TEE_EP_DATA_MEM_PARCELS:
		/* Nothing is proxied, nothing is said, no parcel yet. */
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
		return probe_endpoint(buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_SERVICE:
		return probe_service(buf, len, resp_max, resp_len);
	case RPMI_TEE_CALL:
		return tee_call(c, self, buf, len, resp_max, resp_len);
	case RPMI_TEE_PROBE_MEMORY_PARCEL:
	case RPMI_TEE_PROBE_MEMORY_PARCEL_MEMORY:
	case RPMI_TEE_SIGNAL_BUS_SETUP:
	case RPMI_TEE_SIGNAL_BUS_TEARDOWN:
	case RPMI_TEE_SIGNAL_RAISE:
	case RPMI_TEE_SIGNAL_RETRIEVE:
	case RPMI_TEE_MEMORY_PARCEL_CREATE:
	case RPMI_TEE_MEMORY_PARCEL_APPEND:
	case RPMI_TEE_MEMORY_PARCEL_ACCEPT:
	case RPMI_TEE_MEMORY_PARCEL_ACCEPT_MEMORY:
	case RPMI_TEE_MEMORY_PARCEL_RELEASE:
	case RPMI_TEE_MEMORY_PARCEL_RECLAIM:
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
