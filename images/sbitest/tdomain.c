// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * The code of the domains "trusted" and "island". It runs from this image,
 * which those domains can read and execute but not write: no variable of
 * the payload is theirs to use, no printf(), only the stack, their own
 * memory and the shared page.
 */

#include <riscv/csr.h>
#include <atomic.h>
#include <compiler.h>
#include <io.h>
#include <stdbool.h>
#include <stdint.h>
#include <types_ext.h>
#include <util.h>

#include "sbicall.h"
#include "tdomain.h"

static void say(const char *s)
{
	while (*s)
		sbi_call1(SBI_EXT_DBCN, SBI_DBCN_CONSOLE_WRITE_BYTE,
			  (unsigned char)*s++);
}

static bool unit_on(unsigned long field)
{
	csr_set(sstatus, field);
	return !trusted_unit_probe(field == SSTATUS_VS);
}

static unsigned long units_set(unsigned long x)
{
	unsigned long v = 0;

	if (unit_on(SSTATUS_FS)) {
		v |= BIT(4) | (fp_get() || fp_get_inv() != ~UL(0) ? BIT(0) : 0);
		fp_set(x);
	}
	if (unit_on(SSTATUS_VS)) {
		v |= BIT(5) | (vec_peek() ? BIT(1) : 0);
		vec_set(x);
	}
	return v;
}

static unsigned long units_get(unsigned long x)
{
	unsigned long v = 0;

	if (unit_on(SSTATUS_FS) && fp_get() == x && fp_get_inv() == x)
		v |= BIT(0);
	/* Cleared rather than kept: vtype.vill, which vl = 0 gives away. */
	if (unit_on(SSTATUS_VS) && vec_vl() && vec_get() == x &&
	    vec_get_inv() == x)
		v |= BIT(1);
	return v;
}

/*
 * ---- the firmware's per-hart services, which are per domain ----------------
 */

/* Function ids the firmware keeps to itself. */
#define SBI_SSE_READ_ATTRS 0
#define SBI_SSE_REGISTER 2
#define SBI_SSE_UNREGISTER 3
#define SBI_DBTR_NUM_TRIGGERS 0
#define SBI_DBTR_SET_SHMEM 1
#define SBI_DBTR_READ 2
#define SBI_DBTR_INSTALL 3
#define SBI_DBTR_UNINSTALL 5

#define FW_COUNTER 32 /* the first firmware counter */
#define FW_EVENT ((SBI_PMU_EVENT_TYPE_FW << 16) | SBI_PMU_FW_SET_TIMER)
#define MARK_ADDR(who) (0x1000 + 8 * (who))
#define TDATA1_EXEC_S \
	(SHIFT_UL(2, __RISCV_XLEN__ - 4) | BIT(2) | BIT(4)) /* mcontrol */
#define DBTR_MAPPED BIT(0)

static long sse_attr(unsigned long attr, unsigned long *mem)
{
	mem[0] = ~UL(0);
	if (sbi_call(SBI_EXT_SSE, SBI_SSE_READ_ATTRS, UL(0xffff0000), attr, 1,
		     (unsigned long)mem, 0)
		    .error)
		return -1;
	return (long)mem[0];
}

static bool have(unsigned long eid)
{
	return sbi_call1(SBI_EXT_BASE, SBI_BASE_PROBE_EXTENSION, eid).value;
}

static unsigned long triggers(unsigned long *mem)
{
	if (!have(SBI_EXT_DBTR) || sbi_call3(SBI_EXT_DBTR, SBI_DBTR_SET_SHMEM,
					     (unsigned long)mem, 0, 0)
					   .error)
		return 0;
	return (unsigned long)sbi_call1(SBI_EXT_DBTR, SBI_DBTR_NUM_TRIGGERS, 0)
		.value;
}

/* Trigger 'i' the way the hardware has it: mem[0..3] = state, tdata1-3. */
static bool trigger_read(unsigned long i, unsigned long *mem)
{
	return !sbi_call2(SBI_EXT_DBTR, SBI_DBTR_READ, i, 1).error;
}

/* Nothing of anybody's: what a domain finds on a hart it has not used. */
unsigned long services_pristine(unsigned long *mem)
{
	unsigned long bad = 0, n = 0;

	if (sbi_call1(SBI_EXT_FWFT, SBI_FWFT_GET, SBI_FWFT_MISALIGNED_EXC_DELEG)
	    .value)
		bad |= BIT(0);
	if (have(SBI_EXT_PMU) &&
	    sbi_call1(SBI_EXT_PMU, SBI_PMU_COUNTER_FW_READ, FW_COUNTER).error !=
		    SBI_ERR_INVALID_PARAM)
		bad |= BIT(1);
	if (have(SBI_EXT_SSE) && (sse_attr(0, mem) & 3) != 0)
		bad |= BIT(2);
	n = triggers(mem);
	for (unsigned long i = 0; i < n; i++)
		if (!trigger_read(i, mem) || (mem[0] & DBTR_MAPPED) || mem[2])
			bad |= BIT(3);
	return bad;
}

unsigned long services_mark(unsigned long who, unsigned long *mem)
{
	unsigned long bad = 0;

	long rc = 0;

	/*
	 * The untrusted side has the feature off and locked (the FWFT test saw
	 * to that, if this does not), which the other one is not to notice.
	 */
	if (who == SERVICES_TRUSTED)
		rc = sbi_call3(SBI_EXT_FWFT, SBI_FWFT_SET,
			       SBI_FWFT_MISALIGNED_EXC_DELEG, 1, 0)
			     .error;
	else
		rc = sbi_call3(SBI_EXT_FWFT, SBI_FWFT_SET,
			       SBI_FWFT_MISALIGNED_EXC_DELEG, 0,
			       SBI_FWFT_SET_FLAG_LOCK)
			     .error;
	if (rc && (who == SERVICES_TRUSTED || rc != SBI_ERR_DENIED_LOCKED))
		bad |= BIT(0);
	if (have(SBI_EXT_PMU)) {
		/*
		 * A firmware counter that counts set_timer calls: 'who' of
		 * them.
		 */
		if (sbi_call(SBI_EXT_PMU, SBI_PMU_COUNTER_CONFIG_MATCHING,
			     FW_COUNTER, 1,
			     SBI_PMU_CFG_FLAG_CLEAR_VALUE |
			     SBI_PMU_CFG_FLAG_AUTO_START,
			     FW_EVENT, 0)
			    .value != FW_COUNTER)
			bad |= BIT(1);
		for (unsigned long i = 0; i < who; i++)
			sbi_call2(SBI_EXT_TIME, SBI_TIME_SET_TIMER, ~UL(0),
				  ~UL(0));
	}
	if (have(SBI_EXT_SSE) &&
	    sbi_call3(SBI_EXT_SSE, SBI_SSE_REGISTER, UL(0xffff0000),
		      CONFIG_SBITEST_LOAD_ADDR, who)
		    .error)
		bad |= BIT(2);
	if (triggers(mem)) {
		mem[0] = 0;
		mem[1] = TDATA1_EXEC_S;
		mem[2] = MARK_ADDR(who);
		mem[3] = 0;
		if (sbi_call1(SBI_EXT_DBTR, SBI_DBTR_INSTALL, 1).error)
			bad |= BIT(3);
	}
	return bad;
}

unsigned long services_check(unsigned long who, unsigned long *mem)
{
	unsigned long bad = 0, n = 0, mine = 0;
	bool trusted = false;
	long rc = 0;

	rc = sbi_call3(SBI_EXT_FWFT, SBI_FWFT_SET,
		       SBI_FWFT_MISALIGNED_EXC_DELEG, 1, 0)
		     .error;
	trusted = who == SERVICES_TRUSTED;
	if (sbi_call1(SBI_EXT_FWFT, SBI_FWFT_GET, SBI_FWFT_MISALIGNED_EXC_DELEG)
	    .value != trusted ||
	    rc != (who == SERVICES_TRUSTED ? SBI_SUCCESS :
		   SBI_ERR_DENIED_LOCKED))
		bad |= BIT(0);
	if (have(SBI_EXT_PMU) &&
	    sbi_call1(SBI_EXT_PMU, SBI_PMU_COUNTER_FW_READ, FW_COUNTER).value !=
		    (long)who)
		bad |= BIT(1);
	if (have(SBI_EXT_SSE) &&
	    ((sse_attr(0, mem) & 3) != 1 || sse_attr(5, mem) != (long)who))
		bad |= BIT(2);
	n = triggers(mem);
	for (unsigned long i = 0; i < n; i++) {
		if (!trigger_read(i, mem))
			bad |= BIT(3);
		else if (mem[0] & DBTR_MAPPED)
			mine += mem[2] == MARK_ADDR(who) ? 1 : 2;
	}
	if (n && mine != 1)
		bad |= BIT(3);
	return bad;
}

void services_clean(unsigned long *mem)
{
	if (have(SBI_EXT_PMU))
		sbi_call3(SBI_EXT_PMU, SBI_PMU_COUNTER_STOP, FW_COUNTER, 1,
			  SBI_PMU_STOP_FLAG_RESET);
	if (have(SBI_EXT_SSE))
		sbi_call1(SBI_EXT_SSE, SBI_SSE_UNREGISTER, UL(0xffff0000));
	if (triggers(mem)) {
		sbi_call2(SBI_EXT_DBTR, SBI_DBTR_UNINSTALL, 0, ~UL(0));
		sbi_call3(SBI_EXT_DBTR, SBI_DBTR_SET_SHMEM, ~UL(0), ~UL(0), 0);
	}
}

/* ---- management mode, served through REQUEST_FORWARD ------------------- */

#define MPXY_SET_SHMEM 1
#define MPXY_READ_ATTRS 3
#define MPXY_WRITE_ATTRS 4
#define MPXY_SEND_WITH_RESP 5
#define MPXY_GET_NOTIFICATIONS 7
#define MPXY_ATTR_MSI_CONTROL 7
#define RPMI_GROUP_MM 0x000b
#define RPMI_GROUP_TEE 0x0010
#define REQFWD_ENABLE_NOTIFICATION 1
#define REQFWD_RETRIEVE 2
#define REQFWD_COMPLETE 3
#define TEE_PROBE_SELF 4
#define TEE_PROBE_MEMORY_PARCEL 6
#define TEE_SIGNAL_BUS_SETUP 0x09
#define TEE_SIGNAL_BUS_TEARDOWN 0x0a
#define TEE_SIGNAL_RAISE 0x0b
#define TEE_SIGNAL_RETRIEVE 0x0c
#define TEE_PARCEL_ACCEPT 0x0f
#define TEE_PARCEL_ACCEPT_MEMORY 0x10
#define TEE_PARCEL_RELEASE 0x11
#define TEE_CALL 0x17
#define TEE_ACCESS_RW (BIT(29) | BIT(30))
#define RPMI_ERR_NO_DATA (-14)
#define RPMI_ERR_NOT_SUPPORTED (-2)
#define MM_MSI_DATA U(0xfeed)

/*
 * 'channel': the one the requests are taken from, the queue's or the bridge's.
 */
static long reqfwd_call(unsigned long channel, uint32_t *page,
			unsigned long service, unsigned long len)
{
	struct sbiret ret = sbi_call3(SBI_EXT_MPXY, MPXY_SEND_WITH_RESP,
				      channel, service, len);

	return ret.error ? ret.error : (long)(int32_t)page[0];
}

static uint64_t time_now(void)
{
#if __RISCV_XLEN__ == 32
	return reg_pair_to_64(csr_read(timeh), csr_read(time));
#else
	return csr_read(time);
#endif
}

/*
 * One forwarded MM_COMMUNICATE, already retrieved into 'msg' (header, then
 * data).
 */
static void mm_communicate(unsigned long channel, uint32_t *page,
			   const uint32_t *msg, unsigned long *flags)
{
	vaddr_t in = (vaddr_t)DOM_SHARED + msg[2];
	vaddr_t out = (vaddr_t)DOM_SHARED + msg[4];
	uint32_t size = msg[3];

	if (size == MM_DROP_SIZE) {
		/*
		 * Too late on purpose: the producer has given up, and this is
		 * refused.
		 */
		uint64_t until = time_now() + 3 * (MM_TIMEOUT_US * ULL(10));

		while (time_now() < until)
			;
		page[0] = 0;
		page[1] = 0;
		WRITE_ONCE(DOM_SHARED->mm_dropped,
			   (unsigned long)(reqfwd_call(channel, page,
						       REQFWD_COMPLETE, 8) +
					   1));
		return;
	}
	if (size > msg[5])
		*flags |= MM_BAD;
	for (uint32_t i = 0; i < size && size <= msg[5]; i++)
		io_write8(out + i, io_read8(in + size - 1 - i) ^ MM_XOR);
	page[0] = 0;
	page[1] = size;
	if (reqfwd_call(channel, page, REQFWD_COMPLETE, 8))
		*flags |= MM_BAD;
}

static unsigned long mm_serve(unsigned long hartid, unsigned long count)
{
	/*
	 * Pages of this hart's in the domain's memory: MPXY's, and a word for
	 * the MSI.
	 */
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	vaddr_t msi = DOM_TMEM + 0x80 + 4 * hartid;
	unsigned long flags = 0, served = 0;
	uint32_t msg[8] = {};

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return MM_BAD;
	/* A channel is its owner's to see, and nobody else's. */
	if (!sbi_call3(SBI_EXT_MPXY, MPXY_READ_ATTRS, DOM_CHANNEL_REQFWD, 0, 1)
	    .error &&
	    sbi_call3(SBI_EXT_MPXY, MPXY_READ_ATTRS, DOM_CHANNEL_MM, 0, 1)
			    .error == SBI_ERR_NOT_SUPPORTED)
		flags |= MM_SAW_OWN_CHANNELS;

	/* To be told of a message: the group's one event, and an MSI for it. */
	page[0] = 1;
	page[1] = 1;
	if (reqfwd_call(DOM_CHANNEL_REQFWD, page, REQFWD_ENABLE_NOTIFICATION,
			8))
		flags |= MM_BAD;
	io_write32(msi, 0);
	page[0] = 1;
	page[1] = (uint32_t)(unsigned long)msi;
	page[2] = (uint32_t)((uint64_t)(unsigned long)msi >> 32);
	page[3] = MM_MSI_DATA;
	if (sbi_call3(SBI_EXT_MPXY, MPXY_WRITE_ATTRS, DOM_CHANNEL_REQFWD,
		      MPXY_ATTR_MSI_CONTROL, 4)
		    .error)
		flags |= MM_BAD;
	csr_clear(sip, BIT(IRQ_S_SOFT));

	/*
	 * A message may have been there before anybody asked to be told: look
	 * once.
	 */
	for (bool told = true;
	     served < count && !READ_ONCE(DOM_SHARED->release); told = false) {
		unsigned long got = 0, pieces = 0;
		long rc = 0;

		/* From then on nothing happens until the MSI says so. */
		while (!told && io_read32(msi) != MM_MSI_DATA &&
		       !READ_ONCE(DOM_SHARED->release))
			;
		if (io_read32(msi) == MM_MSI_DATA) {
			io_write32(msi, 0);
			flags |= MM_SAW_MSI;
			if (csr_read(sip) & BIT(IRQ_S_SOFT))
				flags |= MM_SAW_SSIP;
			csr_clear(sip, BIT(IRQ_S_SOFT));
			/*
			 * Past the events state: the event, its data the
			 * message's header.
			 */
			if (sbi_call1(SBI_EXT_MPXY, MPXY_GET_NOTIFICATIONS,
				      DOM_CHANNEL_REQFWD)
					    .value >= 12 &&
			    (page[4] >> 16) == 1 &&
			    (page[5] & 0xffff) == RPMI_GROUP_MM)
				flags |= MM_SAW_EVENT;
		}

		/*
		 * Every message there is: only the first one of a burst is
		 * announced.
		 */
		for (;;) {
			do {
				page[0] = (uint32_t)got;
				rc = reqfwd_call(DOM_CHANNEL_REQFWD, page,
						 REQFWD_RETRIEVE, 4);
				if (rc || got + page[2] > sizeof(msg))
					break;
				for (uint32_t i = 0; i < page[2]; i += 4)
					msg[(got + i) / 4] = page[3 + i / 4];
				got += page[2];
				pieces++;
			} while (page[1]);
			if (rc == RPMI_ERR_NO_DATA)
				break;
			if (rc || got != 24 ||
			    (msg[0] & 0xffff) != RPMI_GROUP_MM) {
				flags |= MM_BAD;
				break;
			}
			if (pieces > 1)
				flags |= MM_SAW_PIECES;
			mm_communicate(DOM_CHANNEL_REQFWD, page, msg, &flags);
			served++;
			got = 0;
			pieces = 0;
		}
	}
	return served | flags;
}

unsigned long instret_coarse(void)
{
	return (csr_read(instret) >> 16) & INSTRET_COARSE_MASK;
}

/*
 * A forwarded TEE_CALL, retrieved into 'msg' (header, then SENDER_ID,
 * TARGET_ID, SERVICE[4], DATA_LEN, DATA): the service answers the bytes in
 * reverse order, each xor TEE_XOR. 'self' is this endpoint's id, 0 if
 * unknown.
 */
static void tee_call_serve(unsigned long channel, uint32_t *page,
			   const uint32_t *msg, unsigned long len,
			   uint32_t self, unsigned long *flags)
{
	const uint8_t *data = (const uint8_t *)&msg[9];
	uint8_t *out = (uint8_t *)&page[2];
	uint32_t data_len = msg[8];

	if (len < 8 + 28 || data_len > len - 8 - 28) {
		*flags |= MM_BAD;
		data_len = 0;
	}
	if (self && msg[3] == self)
		*flags |= MM_SAW_TEE_SELF;
	for (uint32_t i = 0; i < data_len; i++)
		out[i] = data[data_len - 1 - i] ^ TEE_XOR;
	page[0] = 0;
	page[1] = data_len;
	if (reqfwd_call(channel, page, REQFWD_COMPLETE,
			8 + ROUNDUP2(data_len, 4)))
		*flags |= MM_BAD;
	else
		*flags |= MM_SAW_TEE;
}

/*
 * Accept parcel 'id' as the TEE, on its own channel: the first word of the
 * memory, or the negative status of what failed.
 */
static unsigned long parcel_accept(unsigned long hartid, uint32_t id,
				   uint32_t nonce)
{
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	uint32_t self = 0, creator = 0, creator_access = 0, access = 0;
	unsigned long base = 0, value = 0;
	long rc = 0;

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return (unsigned long)-100;
	rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page, TEE_PROBE_SELF, 0);
	self = page[1];
	/* Who created it, with what access, and what this one is given. */
	page[0] = id;
	page[1] = self;
	if (!rc)
		rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page,
				 TEE_PROBE_MEMORY_PARCEL, 8);
	if (!rc) {
		creator = page[6];
		creator_access = page[7] & ~U(3);
		for (uint32_t i = 1; i < page[5]; i++)
			if (page[6 + 2 * i] == self)
				access = page[7 + 2 * i] & ~U(3);
	}
	page[0] = id;
	page[1] = nonce;
	page[2] = self;
	page[3] = access;
	page[4] = creator;
	page[5] = creator_access;
	page[6] = 0; /* the others checked, no hint, no zeroing */
	page[7] = 0;
	page[8] = 0;
	page[9] = 16; /* pages at most */
	page[10] = 1; /* the other receiver, as this one knows it */
	page[11] = creator;
	page[12] = creator_access;
	if (!rc)
		rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page,
				 TEE_PARCEL_ACCEPT, 52);
	/*
	 * Wrong on purpose: the creator is not a receiver. Then as it should
	 * be: no other receiver.
	 */
	if (rc == -3) {
		page[0] = id;
		page[1] = nonce;
		page[2] = self;
		page[3] = access;
		page[4] = creator;
		page[5] = creator_access;
		page[6] = 0;
		page[7] = 0;
		page[8] = 0;
		page[9] = 16;
		page[10] = 0;
		rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page,
				 TEE_PARCEL_ACCEPT, 44);
	}
	if (!rc && page[2] >= 1) {
		base = (unsigned long)(page[4] & ~U(0xfff));
		/* The rest of the blocks, if the answer did not hold them. */
		while (!rc && page[3]) {
			page[1] = page[2];
			page[0] = id;
			rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page,
					 TEE_PARCEL_ACCEPT_MEMORY, 8);
		}
	}
	if (!rc)
		value = trusted_probe(base, 0) ?
				(unsigned long)-101 :
				io_read32(base);
	sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, ~UL(0), ~UL(0), 0);
	return rc ? (unsigned long)rc : value;
}

/* Raise 'signal' to 'target' on the TEE's own channel: the status. */
static unsigned long signal_raise(unsigned long hartid, uint32_t target,
				  uint32_t signal)
{
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	long rc = 0;

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return (unsigned long)-100;
	page[0] = target;
	page[1] = 1;
	page[2] = signal;
	rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page, TEE_SIGNAL_RAISE, 12);
	sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, ~UL(0), ~UL(0), 0);
	return (unsigned long)rc;
}

/* What is pending for the TEE: the first signal, how many, from whom. */
static unsigned long signal_retrieve(unsigned long hartid)
{
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	unsigned long value = 0;
	long rc = 0;

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return (unsigned long)-100;
	rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page, TEE_SIGNAL_RETRIEVE,
			 0);
	if (!rc)
		value = page[4] | (page[3] & 0xff) << 8 |
			(page[2] & 0xff) << 16 | (page[1] >> 16) << 24;
	sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, ~UL(0), ~UL(0), 0);
	return rc ? (unsigned long)rc : value;
}

/* Release parcel 'id': what reading its page does afterwards. */
static unsigned long parcel_release(unsigned long hartid, uint32_t id,
				    bool zero)
{
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	long rc = 0;

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return (unsigned long)-100;
	rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page, TEE_PROBE_SELF, 0);
	page[3] = page[1];
	page[0] = id;
	page[1] = zero ? BIT(31) : 0;
	page[2] = 1;
	if (!rc)
		rc = reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page,
				 TEE_PARCEL_RELEASE, 16);
	sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, ~UL(0), ~UL(0), 0);
	return rc ? (unsigned long)rc :
		    (unsigned long)trusted_probe(DOM_PARCEL_PAGE, 0);
}

/*
 * Requests of the bridge. Nothing here gives the hart back: asking for a
 * message when there is none does, and so does completing one; either call
 * returns when the hart comes with the next request.
 */
static unsigned long bridge_serve(unsigned long hartid, unsigned long count)
{
	uint32_t *page = (uint32_t *)(DOM_TMEM + 0x40000 + 0x1000 * hartid);
	unsigned long flags = 0, served = 0;
	uint32_t msg[64] = {}, self = 0;

	if (sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, (unsigned long)page, 0, 0)
	    .error)
		return MM_BAD;
	/* Who this is, as the TEE group's endpoint, if it has the channel. */
	if (!reqfwd_call(DOM_CHANNEL_TEE_TRUSTED, page, TEE_PROBE_SELF, 0))
		self = page[1];
	while (served < count) {
		unsigned long got = 0;
		long rc = 0;

		do {
			page[0] = (uint32_t)got;
			rc = reqfwd_call(DOM_CHANNEL_BRIDGE, page,
					 REQFWD_RETRIEVE, 4);
			if (rc || got + page[2] > sizeof(msg))
				break;
			for (uint32_t i = 0; i < page[2]; i += 4)
				msg[(got + i) / 4] = page[3 + i / 4];
			got += page[2];
		} while (page[1]);
		if (rc || got < 8) {
			flags |= MM_BAD;
			break;
		}
		switch (msg[0] & 0xffff) {
		case RPMI_GROUP_MM:
			if (got != 24)
				flags |= MM_BAD;
			mm_communicate(DOM_CHANNEL_BRIDGE, page, msg, &flags);
			break;
		case RPMI_GROUP_TEE:
			if (((msg[0] >> 16) & 0xff) == TEE_CALL) {
				tee_call_serve(DOM_CHANNEL_BRIDGE, page, msg,
					       got, self, &flags);
				break;
			}
			/* A signal bus to or from this one: yes to both. */
			if (((msg[0] >> 16) & 0xff) == TEE_SIGNAL_BUS_SETUP ||
			    ((msg[0] >> 16) & 0xff) ==
				    TEE_SIGNAL_BUS_TEARDOWN) {
				page[0] = msg[3] == self ? 0 : (uint32_t)-4;
				if (reqfwd_call(DOM_CHANNEL_BRIDGE, page,
						REQFWD_COMPLETE, 4))
					flags |= MM_BAD;
				break;
			}
			fallthrough;
		default:
			flags |= MM_BAD;
			page[0] = (uint32_t)RPMI_ERR_NOT_SUPPORTED;
			reqfwd_call(DOM_CHANNEL_BRIDGE, page, REQFWD_COMPLETE,
				    4);
			break;
		}
		served++;
	}
	sbi_call3(SBI_EXT_MPXY, MPXY_SET_SHMEM, ~UL(0), ~UL(0), 0);
	return served | flags;
}

/*
 * The hart is here on a visit: is this domain told that it is wanted back?
 */
static unsigned long yield_wait(unsigned long ticks)
{
	unsigned long seen = csr_read(sip) & BIT(IRQ_S_SOFT) ? BIT(0) : 0;
	uint64_t until = time_now() + ticks;

	while (time_now() < until && !(csr_read(sip) & BIT(IRQ_S_SOFT)))
		;
	if (csr_read(sip) & BIT(IRQ_S_SOFT))
		seen |= BIT(1);
	return seen;
}

/* Exit with 'value', and again with the answer to every command that comes. */
static void __noreturn trusted_serve(unsigned long hartid, unsigned long value)
{
	/*
	 * A page of its own for every hart, past the word trusted_main() uses.
	 */
	unsigned long *scratch =
		(unsigned long *)(DOM_TMEM + 0x1000 * (hartid + 1));

	for (;;) {
		struct sbiret ret =
			sbi_call1(SBI_EXT_FW_DOMAIN, SBI_FW_DOMAIN_EXIT, value);
		struct sbiret started = {};
		unsigned long param = (unsigned long)ret.value >> 8;

		/*
		 * An exit that fails has nowhere to go: say so the only way
		 * left.
		 */
		if (ret.error) {
			say("  trusted: exit failed\n");
			value = ~UL(0);
			continue;
		}
		switch (ret.value & 0xff) {
		case TCMD_ECHO:
			value = 3 * param + 1;
			break;
		case TCMD_UNITS_SET:
			value = units_set(param);
			break;
		case TCMD_UNITS_GET:
			value = units_get(param);
			break;
		case TCMD_MPXY_SHMEM:
			/* GET_CHANNEL_IDS */
			value = sbi_call1(SBI_EXT_MPXY, 2, 0).error ==
				SBI_ERR_NO_SHMEM;
			break;
		case TCMD_HYP_SET:
			value = hyp_set(param);
			break;
		case TCMD_HYP_GET:
			value = hyp_holds(param);
			break;
		case TCMD_BRIDGE_SERVE:
			value = bridge_serve(hartid, param);
			break;
		case TCMD_PARCEL_ACCEPT:
			value = parcel_accept(hartid, param & 0xff,
					      (uint32_t)(param >> 8));
			break;
		case TCMD_PARCEL_RELEASE:
			value = parcel_release(hartid, param & 0xff,
					       param & BIT(8));
			break;
		case TCMD_PEEK:
			value = (unsigned long)trusted_probe(param << 12, 0);
			break;
		case TCMD_SIGNAL_RAISE:
			value = signal_raise(hartid, param & 0xff,
					     (uint32_t)(param >> 8));
			break;
		case TCMD_SIGNAL_RETRIEVE:
			value = signal_retrieve(hartid);
			break;
		case TCMD_YIELD:
			value = yield_wait(param);
			break;
		case TCMD_WAIT:
			WRITE_ONCE(DOM_SHARED->waiting, hartid + 1);
			while (!READ_ONCE(DOM_SHARED->release))
				;
			WRITE_ONCE(DOM_SHARED->waiting, 0);
			value = TCMD_WAIT_DONE;
			break;
		case TCMD_SERVICES_SET:
			value = services_pristine(scratch) |
				services_mark(SERVICES_TRUSTED, scratch) << 8;
			break;
		case TCMD_SERVICES_GET:
			value = services_check(SERVICES_TRUSTED, scratch);
			break;
		case TCMD_MM_SERVE:
			value = mm_serve(hartid, param);
			break;
		case TCMD_INSTRET:
			value = instret_coarse();
			break;
		case TCMD_START:
			started = sbi_call3(SBI_EXT_HSM, SBI_HSM_HART_START,
					    param,
					    CONFIG_SBITEST_LOAD_ADDR + 12,
					    TSEC_OPAQUE);
			value = (unsigned long)started.error;
			break;
		default:
			value = ~UL(0);
			break;
		}
	}
}

void trusted_main(unsigned long hartid, unsigned long arg1)
{
	unsigned long *mine = (unsigned long *)DOM_TMEM;
	unsigned long fail = 0;

	say("  trusted: booting\n");
	if (csr_read(satp) || csr_read(sie))
		fail |= BIT(0);
	if (csr_read(sstatus) & (BIT(1) | SSTATUS_FS | SSTATUS_VS))
		fail |= BIT(1);
	WRITE_ONCE(*mine, 0x7e57 + hartid);
	if (READ_ONCE(*mine) != 0x7e57 + hartid)
		fail |= BIT(2);
	if (sbi_call0(SBI_EXT_FW_DOMAIN, SBI_FW_DOMAIN_SELF).value !=
	    DOM_TRUSTED)
		fail |= BIT(3);
	/* Not the system's master: no reset, no say over other domains. */
	if (sbi_call2(SBI_EXT_SRST, SBI_SRST_SYSTEM_RESET,
		      SBI_SRST_TYPE_SHUTDOWN, 0)
		    .error != SBI_ERR_DENIED)
		fail |= BIT(4);
	if (sbi_call1(SBI_EXT_FW_DOMAIN, SBI_FW_DOMAIN_STOP, DOM_UNTRUSTED)
	    .error != SBI_ERR_DENIED)
		fail |= BIT(5);
	/* Its memory and the shared page, the image read-only, and no more. */
	if (trusted_probe(DOM_IMEM, 0) != CAUSE_LOAD_ACCESS)
		fail |= BIT(6);
	if (trusted_probe(CONFIG_SBITEST_LOAD_ADDR + CONFIG_SBITEST_SIZE, 0) !=
	    CAUSE_LOAD_ACCESS)
		fail |= BIT(7);
	if (trusted_probe(CONFIG_SBITEST_LOAD_ADDR, 1) != CAUSE_STORE_ACCESS)
		fail |= BIT(8);
	if (trusted_probe(CONFIG_SBITEST_LOAD_ADDR, 0) ||
	    trusted_probe(DOM_SHARED_PROBE, 1))
		fail |= BIT(9);
#ifdef CONFIG_PLAT_QEMU_VIRT
	/*
	 * Nor the devices the firmware uses itself, which with Smepmp have
	 * rules ahead of a domain's: the console, and the test finisher that
	 * would let a domain without the right to reset anything do it anyway.
	 */
	if (trusted_probe(UL(0x10000005), 0) != CAUSE_LOAD_ACCESS ||
	    trusted_probe(UL(0x100000), 0) != CAUSE_LOAD_ACCESS)
		fail |= BIT(13);
#endif
	/* Nor can it hand the firmware an address that is not its own. */
	if (sbi_call3(SBI_EXT_DBCN, SBI_DBCN_CONSOLE_WRITE, 1, DOM_IMEM, 0)
	    .error != SBI_ERR_INVALID_PARAM)
		fail |= BIT(10);
	/* The island's hart is not one it can see. */
	if (READ_ONCE(DOM_SHARED->island_hart) &&
	    sbi_call1(SBI_EXT_HSM, SBI_HSM_HART_GET_STATUS,
		      READ_ONCE(DOM_SHARED->island_hart) - 1)
			    .error != SBI_ERR_INVALID_PARAM)
		fail |= BIT(11);
	/*
	 * Entering is by leave of the domain entered: nobody has this one's, or
	 * the root's.
	 */
	if (sbi_call2(SBI_EXT_FW_DOMAIN, SBI_FW_DOMAIN_ENTER, DOM_UNTRUSTED, 0)
	    .error != SBI_ERR_DENIED ||
	    sbi_call2(SBI_EXT_FW_DOMAIN, SBI_FW_DOMAIN_ENTER, 0, 0).error !=
		    SBI_ERR_DENIED)
		fail |= BIT(12);
	trusted_serve(hartid, fail);
}

void trusted_secondary_main(unsigned long hartid, unsigned long opaque)
{
	WRITE_ONCE(DOM_SHARED->tsec_opaque, opaque);
	WRITE_ONCE(DOM_SHARED->tsec, hartid + 1);
	trusted_serve(hartid, TSEC_FIRST_EXIT);
}

void island_main(unsigned long hartid)
{
	WRITE_ONCE(DOM_SHARED->island_hart, hartid + 1);
	atomic_add_ulong(&DOM_SHARED->island_boots, 1);
	for (;;)
		atomic_add_ulong(&DOM_SHARED->beat, 1);
}
