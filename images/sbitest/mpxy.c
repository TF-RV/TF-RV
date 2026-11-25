// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/*
 * SBI MPXY tests. The channels lead through the firmware's RPMI client and
 * its shared memory transport to the PuC model (puc.c), which another hart
 * is serving while these run.
 */

#include <io.h>
#include <mpxy.h>
#include <rpmi.h>
#include <util.h>

#include "sbicall.h"
#include "sbitest.h"

#ifdef CONFIG_QEMU_VIRT_RPMI

#define FID_GET_SHMEM_SIZE 0
#define FID_SET_SHMEM 1
#define FID_GET_CHANNEL_IDS 2
#define FID_READ_ATTRS 3
#define FID_WRITE_ATTRS 4
#define FID_SEND_WITH_RESP 5
#define FID_SEND_WITHOUT_RESP 6
#define FID_GET_NOTIFICATIONS 7

#define CH_CLOCK CONFIG_QEMU_VIRT_RPMI_CHANNEL_BASE
#define CH_VOLTAGE (CONFIG_QEMU_VIRT_RPMI_CHANNEL_BASE + 1)
#define CH_SYSMSI (CONFIG_QEMU_VIRT_RPMI_CHANNEL_BASE + 2)
#define CH_TEST (CONFIG_QEMU_VIRT_RPMI_CHANNEL_BASE + 3)
#define CH_BOGUS UL(0xdead)

#define MAX_DATA (CONFIG_QEMU_VIRT_RPMI_SLOT_SIZE - RPMI_MSG_HDR_SIZE)
#define RPMI_ATTR_BASE UL(0x80000000)

#define CLOCK_GET_NUM_CLOCKS 0x02
#define CLOCK_SET_RATE 0x07
#define CLOCK_GET_RATE 0x08

/* Two shared memory pages; as 32-bit words and as XLEN words. */
static union {
	uint32_t w[MPXY_SHMEM_SIZE / 4];
	unsigned long l[2];
} __aligned(4096) page_a, page_b;

static struct sbiret set_shmem(void *page, unsigned long flags)
{
	return sbi_call3(SBI_EXT_MPXY, FID_SET_SHMEM, (unsigned long)page, 0,
			 flags);
}

static struct sbiret send(unsigned long ch, unsigned long service,
			  unsigned long len)
{
	return sbi_call3(SBI_EXT_MPXY, FID_SEND_WITH_RESP, ch, service, len);
}

static void test_shmem(void)
{
	struct sbiret ret = {};

	ret = sbi_call0(SBI_EXT_MPXY, FID_GET_SHMEM_SIZE);
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(ret.value == (long)MPXY_SHMEM_SIZE, "shared memory size %ld",
	      ret.value);

	/* Nothing works before the shared memory is set. */
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, 0),
		  SBI_ERR_NO_SHMEM);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 0, 1),
		  SBI_ERR_NO_SHMEM);
	CHECK_RET(send(CH_CLOCK, CLOCK_GET_NUM_CLOCKS, 0), SBI_ERR_NO_SHMEM);
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_NOTIFICATIONS, CH_CLOCK),
		  SBI_ERR_NO_SHMEM);

	CHECK_RET(set_shmem((char *)&page_a + 64, 0), SBI_ERR_INVALID_PARAM);
	CHECK_RET(set_shmem(&page_a, 2), SBI_ERR_INVALID_PARAM);
	CHECK_RET(set_shmem((void *)firmware_addr, 0), SBI_ERR_INVALID_ADDRESS);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SET_SHMEM, (unsigned long)&page_a,
			    1, 0),
		  SBI_ERR_INVALID_ADDRESS);
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, 0),
		  SBI_ERR_NO_SHMEM);

	/*
	 * OVERWRITE-RETURN hands back what was set before: nothing, then page
	 * A.
	 */
	CHECK_RET(set_shmem(&page_a, 1), SBI_SUCCESS);
	CHECK(page_a.l[0] == ~UL(0) && page_a.l[1] == ~UL(0),
	      "previous shared memory %lx %lx, expected none", page_a.l[0],
	      page_a.l[1]);
	CHECK_RET(set_shmem(&page_b, 1), SBI_SUCCESS);
	CHECK(page_b.l[0] == (unsigned long)&page_a && page_b.l[1] == 0,
	      "previous shared memory %lx %lx", page_b.l[0], page_b.l[1]);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SET_SHMEM, ~UL(0), ~UL(0), 0),
		  SBI_SUCCESS);
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, 0),
		  SBI_ERR_NO_SHMEM);
	CHECK_RET(set_shmem(&page_a, 0), SBI_SUCCESS);
}

/*
 * The PuC's four, and with domains the two of ours the firmware serves
 * (domain.c), three with the TEE group.
 */
#if defined(CONFIG_QEMU_VIRT_DOMAINS) && defined(CONFIG_MPXY_RPMI_TEE)
#define NR_CHANNELS 7
#elif defined(CONFIG_QEMU_VIRT_DOMAINS)
#define NR_CHANNELS 6
#else
#define NR_CHANNELS 4
#endif

static void test_channels(void)
{
	struct sbiret ret = {};

	ret = sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, 0);
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(page_a.w[0] == 0 && page_a.w[1] == NR_CHANNELS,
	      "remaining %u returned %u", page_a.w[0], page_a.w[1]);
	CHECK(page_a.w[2] == CH_CLOCK && page_a.w[3] == CH_VOLTAGE &&
	      page_a.w[4] == CH_SYSMSI && page_a.w[5] == CH_TEST,
	      "channel ids %x %x %x %x", page_a.w[2], page_a.w[3], page_a.w[4],
	      page_a.w[5]);
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, 3), SBI_SUCCESS);
	CHECK(page_a.w[0] == 0 && page_a.w[1] == NR_CHANNELS - 3 &&
	      page_a.w[2] == CH_TEST,
	      "from index 3: %u %u %x", page_a.w[0], page_a.w[1], page_a.w[2]);
	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_CHANNEL_IDS, NR_CHANNELS),
		  SBI_ERR_INVALID_PARAM);
}

static void test_attributes(void)
{
	struct sbiret ret = {};

	ret = sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 0,
			MPXY_ATTR_STD_COUNT);
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(page_a.w[MPXY_ATTR_MSG_PROT_ID] == MPXY_MSG_PROT_RPMI,
	      "protocol %x", page_a.w[MPXY_ATTR_MSG_PROT_ID]);
	CHECK(page_a.w[MPXY_ATTR_MSG_DATA_MAX_LEN] == MAX_DATA,
	      "max data length %u", page_a.w[MPXY_ATTR_MSG_DATA_MAX_LEN]);
	CHECK(page_a.w[MPXY_ATTR_MSG_SEND_TIMEOUT] &&
	      page_a.w[MPXY_ATTR_MSG_COMPLETION_TIMEOUT] >=
			      page_a.w[MPXY_ATTR_MSG_SEND_TIMEOUT],
	      "timeouts");
	CHECK(page_a.w[MPXY_ATTR_CHANNEL_CAPABILITY] ==
	      (MPXY_CAP_SEND_WITH_RESP | MPXY_CAP_SEND_WITHOUT_RESP |
	       MPXY_CAP_GET_NOTIFICATIONS | MPXY_CAP_EVENTS_STATE |
	       MPXY_CAP_MSI |
	       (CONFIG_MPXY_SSE_EVENTS ? MPXY_CAP_SSE : 0)),
	      "capability %x", page_a.w[MPXY_ATTR_CHANNEL_CAPABILITY]);
	CHECK(page_a.w[MPXY_ATTR_EVENTS_STATE_CONTROL] == 0,
	      "events state on at reset");

	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 0,
			    MPXY_ATTR_STD_COUNT + 1),
		  SBI_ERR_BAD_RANGE);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 0, 0),
		  SBI_ERR_INVALID_PARAM);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 0,
			    MPXY_SHMEM_SIZE / 4 + 1),
		  SBI_ERR_INVALID_PARAM);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_BOGUS, 0, 1),
		  SBI_ERR_NOT_SUPPORTED);

	/* RPMI attributes: what the PuC says about itself and the group. */
	ret = sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, RPMI_ATTR_BASE,
			4);
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(page_a.w[0] == RPMI_GROUP_CLOCK &&
	      page_a.w[1] == RPMI_VERSION(1, 0),
	      "service group %x version %x", page_a.w[0], page_a.w[1]);
	CHECK(page_a.w[2] == PUC_IMPL_ID && page_a.w[3] == PUC_IMPL_VERSION,
	      "implementation %x version %x", page_a.w[2], page_a.w[3]);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK,
			    RPMI_ATTR_BASE, 5),
		  SBI_ERR_BAD_RANGE);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK, 1, 1),
		  SBI_SUCCESS);
	CHECK(page_a.w[0] == RPMI_VERSION(1, 0), "RPMI version %x",
	      page_a.w[0]);

	/* The voltage group is published but the PuC does not implement it. */
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_VOLTAGE,
			    RPMI_ATTR_BASE, 1),
		  SBI_SUCCESS);
	CHECK(page_a.w[0] == RPMI_GROUP_VOLTAGE, "service group %x",
	      page_a.w[0]);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_VOLTAGE,
			    RPMI_ATTR_BASE, 2),
		  SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(send(CH_VOLTAGE, 0x02, 0), SBI_ERR_NOT_SUPPORTED);

	/*
	 * Writes: events state and the MSI are the standard attributes that
	 * take them.
	 */
	page_a.w[0] = 1;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_CLOCK,
			    MPXY_ATTR_EVENTS_STATE_CONTROL, 1),
		  SBI_SUCCESS);
	page_a.w[0] = 0x1234; /* MSI data: fine as such */
	/* not a valid events state: nothing is written */
	page_a.w[1] = 7;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_CLOCK,
			    MPXY_ATTR_MSI_DATA, 2),
		  SBI_ERR_INVALID_PARAM);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_CLOCK,
			    MPXY_ATTR_MSI_DATA, 2),
		  SBI_SUCCESS);
	CHECK(page_a.w[0] == 0 && page_a.w[1] == 1,
	      "MSI data %x, events state %u", page_a.w[0], page_a.w[1]);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_CLOCK,
			    MPXY_ATTR_MSG_PROT_ID, 1),
		  SBI_ERR_BAD_RANGE);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_CLOCK,
			    RPMI_ATTR_BASE, 1),
		  SBI_ERR_BAD_RANGE);
}

static void test_messages(void)
{
	struct sbiret ret = {};
	uint64_t rate = 0;

	ret = send(CH_CLOCK, CLOCK_GET_NUM_CLOCKS, 0);
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(ret.value == 8 && page_a.w[0] == 0 &&
	      page_a.w[1] == PUC_NUM_CLOCKS,
	      "num_clocks: %ld bytes, status %d, %u clocks", ret.value,
	      (int)page_a.w[0], page_a.w[1]);

	page_a.w[0] = 1;
	ret = send(CH_CLOCK, CLOCK_GET_RATE, 4);
	CHECK_RET(ret, SBI_SUCCESS);
	rate = reg_pair_to_64(page_a.w[2], page_a.w[1]);
	CHECK(ret.value == 12 && page_a.w[0] == 0 && rate == puc_clock_rate(1),
	      "get_rate: %ld bytes, status %d, rate %llx", ret.value,
	      (int)page_a.w[0], (unsigned long long)rate);

	page_a.w[0] = 1;
	page_a.w[1] = 0;
	page_a.w[2] = 0x89abcdef;
	page_a.w[3] = 0x01234567;
	ret = send(CH_CLOCK, CLOCK_SET_RATE, 16);
	CHECK(ret.error == 0 && ret.value == 4 && page_a.w[0] == 0, "set_rate");
	page_a.w[0] = 1;
	send(CH_CLOCK, CLOCK_GET_RATE, 4);
	CHECK(page_a.w[1] == 0x89abcdef && page_a.w[2] == 0x01234567,
	      "rate read back %x %x", page_a.w[2], page_a.w[1]);

	/* The service's verdict travels in the STATUS word, not in sbiret. */
	page_a.w[0] = PUC_NUM_CLOCKS;
	ret = send(CH_CLOCK, CLOCK_GET_RATE, 4);
	CHECK(ret.error == 0 && (int)page_a.w[0] == RPMI_ERR_INVALID_PARAM,
	      "bad clock: error %ld status %d", ret.error, (int)page_a.w[0]);
	/*
	 * So does a service that is not there, where the firmware knows nothing
	 * of the group. Of a group it knows, it lets no such thing through, nor
	 * a request that is not as long as the service's requests are.
	 */
	ret = send(CH_TEST, 0x7f, 0);
	CHECK(ret.error == 0 && (int)page_a.w[0] == RPMI_ERR_NOT_SUPPORTED,
	      "bad service: error %ld status %d", ret.error, (int)page_a.w[0]);
	CHECK_RET(send(CH_CLOCK, 0x7f, 0), SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(send(CH_CLOCK, PUC_TEST_ECHO, 4), SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(send(CH_CLOCK, CLOCK_GET_RATE, 0), SBI_ERR_INVALID_PARAM);
	CHECK_RET(send(CH_CLOCK, CLOCK_GET_RATE, 8), SBI_ERR_INVALID_PARAM);
	CHECK_RET(send(CH_CLOCK, CLOCK_SET_RATE, 12), SBI_ERR_INVALID_PARAM);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SEND_WITHOUT_RESP, CH_CLOCK,
			    PUC_TEST_POSTED, 4),
		  SBI_ERR_NOT_SUPPORTED);

	/* The largest message both ways: the echo adds its STATUS word. */
	for (unsigned int i = 0; i < MAX_DATA / 4 - 1; i++)
		page_a.w[i] = 0xa5a50000 + i;
	ret = send(CH_TEST, PUC_TEST_ECHO, MAX_DATA - 4);
	CHECK(ret.error == 0 && ret.value == MAX_DATA,
	      "echo: error %ld, %ld bytes", ret.error, ret.value);
	for (unsigned int i = 0; i < MAX_DATA / 4 - 1; i++)
		CHECK(page_a.w[1 + i] == 0xa5a50000 + i, "echo word %u: %x", i,
		      page_a.w[1 + i]);

	CHECK_RET(send(CH_CLOCK, CLOCK_GET_NUM_CLOCKS, MAX_DATA + 4),
		  SBI_ERR_INVALID_PARAM);
	CHECK_RET(send(CH_CLOCK, CLOCK_GET_RATE, 6), SBI_ERR_INVALID_PARAM);
	CHECK_RET(send(CH_CLOCK, RPMI_SERVICE_NOTIFICATION, 0),
		  SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(send(CH_CLOCK, 0x100, 0), SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(send(CH_BOGUS, CLOCK_GET_NUM_CLOCKS, 0),
		  SBI_ERR_NOT_SUPPORTED);

	/* Posted request: no response, the PuC model shows that it arrived. */
	page_a.w[0] = 0xfeed;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SEND_WITHOUT_RESP, CH_TEST,
			    PUC_TEST_POSTED, 4),
		  SBI_SUCCESS);
	CHECK(WAIT_FOR(READ_ONCE(puc_posted_value) == 0xfeed),
	      "posted request not received");

	/* A leftover acknowledgment in the queue is skipped. */
	page_a.w[0] = 0x57a1e;
	ret = send(CH_TEST, PUC_TEST_STALE_ACK, 4);
	CHECK(ret.error == 0 && ret.value == 8 && page_a.w[1] == 0x57a1e,
	      "stale acknowledgment: error %ld, %ld bytes, %x", ret.error,
	      ret.value, page_a.w[1]);

	/* A PuC that does not answer: timeout, and the channel still works. */
	CHECK_RET(send(CH_TEST, PUC_TEST_SILENT, 0), SBI_ERR_TIMEOUT);
	ret = send(CH_CLOCK, CLOCK_GET_NUM_CLOCKS, 0);
	CHECK(ret.error == 0 && page_a.w[1] == PUC_NUM_CLOCKS,
	      "after a timeout");
}

/*
 * SYSTEM_MSI: what is M-mode's is not S-mode's to touch, and an MSI cannot
 * be aimed at the firmware.
 */
static struct sbiret sysmsi(unsigned long service, uint32_t index,
			    unsigned long len)
{
	page_a.w[0] = index;
	return send(CH_SYSMSI, service, len);
}

static void test_sysmsi(void)
{
	struct sbiret ret = {};

	ret = send(CH_SYSMSI, RPMI_SYSMSI_GET_ATTRIBUTES, 0);
	CHECK(ret.error == 0 && ret.value == 16 && page_a.w[0] == 0 &&
	      page_a.w[1] == PUC_NUM_SYSMSI,
	      "attributes: error %ld, %ld bytes, %u MSIs", ret.error, ret.value,
	      page_a.w[1]);

	/* One of S-mode's: state and target go to the PuC and come back. */
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_ATTRIBUTES, 0, 4);
	CHECK(ret.error == 0 && ret.value == 28 && page_a.w[0] == 0 &&
	      page_a.w[1] == 0,
	      "MSI 0 attributes: error %ld, %ld bytes, status %d", ret.error,
	      ret.value, (int)page_a.w[0]);
	page_a.w[1] = 1;
	ret = sysmsi(RPMI_SYSMSI_SET_MSI_STATE, 0, 8);
	CHECK(ret.error == 0 && page_a.w[0] == 0, "set state");
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_STATE, 0, 4);
	CHECK(ret.error == 0 && page_a.w[0] == 0 && page_a.w[1] == 1,
	      "state read back");
	/* Somewhere in RAM will do for a target: the model sends nothing. */
	page_a.w[1] = (uint32_t)(unsigned long)&page_b;
	page_a.w[2] = (uint32_t)((uint64_t)(unsigned long)&page_b >> 32);
	page_a.w[3] = 0x2a;
	ret = sysmsi(RPMI_SYSMSI_SET_MSI_TARGET, 0, 16);
	CHECK(ret.error == 0 && ret.value == 4 && page_a.w[0] == 0,
	      "set target: %ld %d", ret.error, (int)page_a.w[0]);
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_TARGET, 0, 4);
	CHECK(ret.error == 0 && ret.value == 16 && page_a.w[0] == 0 &&
	      page_a.w[1] == (uint32_t)(unsigned long)&page_b &&
	      page_a.w[3] == 0x2a,
	      "target read back: %x %x", page_a.w[1], page_a.w[3]);

	/*
	 * Not at the firmware, which the PuC would write to on S-mode's behalf.
	 */
	page_a.w[1] = (uint32_t)firmware_addr;
	page_a.w[2] = (uint32_t)((uint64_t)firmware_addr >> 32);
	page_a.w[3] = 0;
	ret = sysmsi(RPMI_SYSMSI_SET_MSI_TARGET, 0, 16);
	CHECK(ret.error == 0 && ret.value == 4 &&
	      (int)page_a.w[0] == RPMI_ERR_INVALID_ADDR,
	      "MSI aimed at the firmware: error %ld status %d", ret.error,
	      (int)page_a.w[0]);
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_TARGET, 0, 4);
	CHECK(page_a.w[1] == (uint32_t)(unsigned long)&page_b,
	      "the target changed all the same");

	/*
	 * The MSI that prefers M-mode and the P2A doorbell: denied, and not
	 * passed on.
	 */
	WRITE_ONCE(puc_sysmsi_requests, 0);
	for (unsigned long svc = RPMI_SYSMSI_GET_MSI_ATTRIBUTES;
	     svc <= RPMI_SYSMSI_GET_MSI_TARGET; svc++) {
		static const uint8_t len[] = { 4, 8, 4, 16, 4 };

		ret = sysmsi(svc, PUC_SYSMSI_MMODE,
			     len[svc - RPMI_SYSMSI_GET_MSI_ATTRIBUTES]);
		CHECK(ret.error == 0 && ret.value == 4 &&
		      (int)page_a.w[0] == RPMI_ERR_DENIED,
		      "M-mode MSI, service %lu: error %ld status %d", svc,
		      ret.error, (int)page_a.w[0]);
		ret = sysmsi(svc, CONFIG_QEMU_VIRT_RPMI_DOORBELL_SYSMSI,
			     len[svc - RPMI_SYSMSI_GET_MSI_ATTRIBUTES]);
		CHECK(ret.error == 0 && (int)page_a.w[0] == RPMI_ERR_DENIED,
		      "doorbell MSI, service %lu: status %d", svc,
		      (int)page_a.w[0]);
	}
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_STATE, PUC_NUM_SYSMSI, 4);
	CHECK(ret.error == 0 && (int)page_a.w[0] == RPMI_ERR_INVALID_PARAM,
	      "MSI out of range");
	CHECK(READ_ONCE(puc_sysmsi_requests) == 0,
	      "the PuC was asked about MSIs %x",
	      READ_ONCE(puc_sysmsi_requests));
	/*
	 * Posted requests have nowhere to put a status: the verdict is the
	 * call's.
	 */
	page_a.w[0] = 0;
	page_a.w[1] = 0;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SEND_WITHOUT_RESP, CH_SYSMSI,
			    RPMI_SYSMSI_SET_MSI_STATE, 8),
		  SBI_SUCCESS);
	page_a.w[0] = PUC_SYSMSI_MMODE;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SEND_WITHOUT_RESP, CH_SYSMSI,
			    RPMI_SYSMSI_SET_MSI_STATE, 8),
		  SBI_ERR_DENIED);
	ret = sysmsi(RPMI_SYSMSI_GET_MSI_STATE, 2, 4);
	CHECK(ret.error == 0 && page_a.w[0] == 0,
	      "an MSI of S-mode's after all that");
}

static struct sbiret get_events(void)
{
	return sbi_call1(SBI_EXT_MPXY, FID_GET_NOTIFICATIONS, CH_TEST);
}

static void make_events(uint32_t count)
{
	page_a.w[0] = count;
	CHECK_RET(send(CH_TEST, PUC_TEST_NOTIFY, 4), SBI_SUCCESS);
}

/* An MSI is a write of 4 bytes: a word of ours will do for a target. */
static uint32_t msi_word;
#define MSI_DATA UL(0xd00d)

static struct sbiret msi_setup(unsigned long addr, uint32_t control)
{
	page_a.w[0] = control;
	page_a.w[1] = (uint32_t)addr;
	page_a.w[2] = (uint32_t)((uint64_t)addr >> 32);
	page_a.w[3] = MSI_DATA;
	return sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_TEST,
			 MPXY_ATTR_MSI_CONTROL, 4);
}

/* Being told of events, rather than asking: by MSI, then by SSE. */
static void test_indication(void)
{
	const unsigned int ev_size = RPMI_EVENT_HDR_SIZE + PUC_EVENT_DATALEN;
	unsigned long event = 0;
	struct sbiret ret = {};

	/*
	 * An MSI that is on goes where the caller could write itself, a word.
	 */
	CHECK_RET(msi_setup(firmware_addr, 1), SBI_ERR_INVALID_PARAM);
	CHECK_RET(msi_setup((unsigned long)&msi_word + 1, 1),
		  SBI_ERR_INVALID_PARAM);
	CHECK_RET(msi_setup(firmware_addr, 0), SBI_SUCCESS);
	CHECK_RET(msi_setup((unsigned long)&msi_word, 1), SBI_SUCCESS);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_READ_ATTRS, CH_TEST,
			    MPXY_ATTR_SSE_EVENT_ID, 5),
		  SBI_SUCCESS);
	event = page_a.w[0];
	CHECK(page_a.w[1] == 1 &&
	      page_a.w[2] == (uint32_t)(unsigned long)&msi_word &&
	      page_a.w[4] == MSI_DATA,
	      "MSI attributes: %x %x %x", page_a.w[1], page_a.w[2],
	      page_a.w[4]);

	/*
	 * Events that come with the answer to a request are found right then.
	 */
	WRITE_ONCE(msi_word, 0);
	make_events(1);
	CHECK(WAIT_FOR(READ_ONCE(msi_word) == MSI_DATA),
	      "no MSI for a notification event");
	ret = get_events();
	CHECK(ret.error == 0 && ret.value == (long)ev_size,
	      "the event: %ld, %ld bytes", ret.error, ret.value);

	/*
	 * Events that come by themselves take the P2A doorbell to be noticed:
	 * where the PuC has one to ring (the firmware asked for it, which takes
	 * interrupt files at machine level) the MSI follows unasked. Without,
	 * the firmware finds them when it next talks to the PuC.
	 */
	WRITE_ONCE(msi_word, 0);
	WRITE_ONCE(puc_later_go, 0);
	page_a.w[0] = 2;
	CHECK_RET(send(CH_TEST, PUC_TEST_NOTIFY_LATER, 4), SBI_SUCCESS);
	CHECK(!READ_ONCE(msi_word), "an MSI before there was an event");
	/* Now the model may: the check above is not a race against it. */
	WRITE_ONCE(puc_later_go, 1);
	if (READ_ONCE(puc_doorbell_rings)) {
		CHECK(WAIT_FOR(READ_ONCE(msi_word) == MSI_DATA),
		      "the P2A doorbell brought no MSI");
	} else {
		CHECK(!WAIT_FOR(READ_ONCE(msi_word)),
		      "an MSI without anybody looking at the queue");
		send(CH_TEST, PUC_TEST_ECHO, 0);
		CHECK(READ_ONCE(msi_word) == MSI_DATA,
		      "events found late brought no MSI");
	}
	printf("  P2A doorbell: %s\n",
	       READ_ONCE(puc_doorbell_rings) ? "interrupt" : "none, polled");
	ret = get_events();
	CHECK(ret.error == 0 && ret.value == (long)(2 * ev_size),
	      "the events: %ld, %ld bytes", ret.error, ret.value);

	/*
	 * Without the MSI it is the channel's SSE event, for who has it
	 * enabled.
	 */
	CHECK_RET(msi_setup(0, 0), SBI_SUCCESS);
	WRITE_ONCE(msi_word, 0);
	if (CONFIG_MPXY_SSE_EVENTS && sse_watch(event)) {
		/* Not for what came before anybody had the event. */
		CHECK(sse_watch_runs() == 0,
		      "an SSE event for old notification events");
		make_events(1);
		CHECK(WAIT_FOR(sse_watch_runs() == 1),
		      "no SSE event %lx for a notification event", event);
		CHECK(!READ_ONCE(msi_word), "an MSI that was turned off");
		make_events(1);
		CHECK(WAIT_FOR(sse_watch_runs() == 2), "no second SSE event");
		sse_unwatch();
		get_events();
	} else {
		CHECK(!CONFIG_MPXY_SSE_EVENTS ||
		      !sbi_call1(SBI_EXT_BASE, SBI_BASE_PROBE_EXTENSION,
				 SBI_EXT_SSE)
				       .value,
		      "SSE event %lx cannot be taken", event);
	}
}

static void test_notifications(void)
{
	const unsigned int ev_size = RPMI_EVENT_HDR_SIZE + PUC_EVENT_DATALEN;
	const unsigned int room = CONFIG_MPXY_RPMI_EVENT_BUF_SIZE / ev_size;
	struct sbiret ret = {};

	/*
	 * The events come with their counts: test_attributes() has that on for
	 * CH_CLOCK.
	 */
	page_a.w[0] = 1;
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_WRITE_ATTRS, CH_TEST,
			    MPXY_ATTR_EVENTS_STATE_CONTROL, 1),
		  SBI_SUCCESS);

	ret = get_events();
	CHECK(ret.error == 0 && ret.value == 0 && page_a.w[1] == 0,
	      "events before any: error %ld, %ld bytes", ret.error, ret.value);

	/*
	 * Disabled until the group's ENABLE_NOTIFICATION service says
	 * otherwise.
	 */
	make_events(2);
	ret = get_events();
	CHECK(ret.error == 0 && ret.value == 0, "events while disabled");
	page_a.w[0] = PUC_EVENT_ID;
	page_a.w[1] = 1;
	ret = send(CH_TEST, RPMI_SERVICE_ENABLE_NOTIFICATION, 8);
	CHECK(ret.error == 0 && page_a.w[0] == 0 && page_a.w[1] == 1,
	      "enable_notification");

	make_events(3);
	ret = get_events();
	CHECK_RET(ret, SBI_SUCCESS);
	CHECK(ret.value == 3 * ev_size, "%ld bytes of events", ret.value);
	CHECK(page_a.w[0] == 0 && page_a.w[1] == 3 && page_a.w[2] == 0,
	      "remaining %u returned %u lost %u", page_a.w[0], page_a.w[1],
	      page_a.w[2]);
	for (unsigned int i = 0; i < 3; i++) {
		const uint32_t *ev = &page_a.w[4 + 3 * i];

		CHECK(RPMI_EVENT_ID(ev[0]) == PUC_EVENT_ID &&
		      RPMI_EVENT_DATALEN(ev[0]) == PUC_EVENT_DATALEN &&
		      ev[1] == i && ev[2] == PUC_EVENT_MAGIC,
		      "event %u: %x %x %x", i, ev[0], ev[1], ev[2]);
	}

	/* More than the firmware buffers: the excess is counted, once. */
	make_events(room + 5);
	ret = get_events();
	CHECK(ret.error == 0 && ret.value == (long)(room * ev_size),
	      "overflow: error %ld, %ld bytes", ret.error, ret.value);
	CHECK(page_a.w[0] == 0 && page_a.w[1] == room && page_a.w[2] == 5,
	      "remaining %u returned %u lost %u", page_a.w[0], page_a.w[1],
	      page_a.w[2]);
	CHECK(page_a.w[5] == 3, "first event after the overflow: sequence %u",
	      page_a.w[5]);
	ret = get_events();
	CHECK(ret.error == 0 && ret.value == 0 && page_a.w[2] == 0,
	      "after the overflow: %ld bytes, lost %u", ret.value, page_a.w[2]);

	CHECK_RET(sbi_call1(SBI_EXT_MPXY, FID_GET_NOTIFICATIONS, CH_BOGUS),
		  SBI_ERR_NOT_SUPPORTED);

	test_indication();
}

void test_mpxy(void)
{
	struct sbiret ret = {};

	printf("mpxy\n");
	ret = sbi_call1(SBI_EXT_BASE, SBI_BASE_PROBE_EXTENSION, SBI_EXT_MPXY);
	CHECK(ret.value != 0, "MPXY not probed");

	test_shmem();
	test_channels();
	printf("mpxy attributes\n");
	test_attributes();
	printf("mpxy messages\n");
	test_messages();
	printf("mpxy system MSIs\n");
	test_sysmsi();
	printf("mpxy notifications\n");
	test_notifications();

	CHECK_RET(sbi_call0(SBI_EXT_MPXY, 8), SBI_ERR_NOT_SUPPORTED);
	CHECK_RET(sbi_call3(SBI_EXT_MPXY, FID_SET_SHMEM, ~UL(0), ~UL(0), 0),
		  SBI_SUCCESS);
}

#else

void test_mpxy(void)
{
}

#endif
