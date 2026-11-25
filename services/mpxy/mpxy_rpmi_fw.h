/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

#ifndef MPXY_RPMI_FW_H
#define MPXY_RPMI_FW_H

/*
 * What the RPMI service groups the firmware serves itself share
 * (mpxy_rpmi_fw.c): the channel, forwarding a request to a domain, the
 * answers every group gives the same way. The TEE group lives in
 * mpxy_rpmi_tee.c.
 */

#include <mpxy.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct domain;
struct reqfwd_queue;

struct fw_channel {
	struct mpxy_channel ch;
	uint16_t group;
	/* REQUEST_FORWARD */
	struct reqfwd_queue *queue;
	const struct domain *owner;
	bool wakeup_ssip;
	bool retrieve_waits;
	unsigned long notify_enabled;
	unsigned long new_message; /* atomic: announced, not fetched yet */
	/* ... of a bridge: the channels it takes requests from */
	bool bridge;
	struct fw_channel *sources, *next_source;
	/* A source: the bridge, and the domain behind it (MM: its host). */
	struct fw_channel *bridge_target; /* NULL: by the queue alone */
	unsigned int target;
	/* MANAGEMENT_MODE */
	uint64_t shmem_base, shmem_size;
	unsigned long token; /* atomic */
	void *priv; /* the group's */
};

/*
 * A channel of 'group' from its node ("riscv,sbi-mpxy-channel-id",
 * "riscv,domain" and the standard attributes), not registered yet; NULL
 * when the node will not do or the pool is full. fw_channel_commit()
 * registers it, and makes it a source of 'bridge' when there is one.
 */
struct fw_channel *fw_channel_new(const void *fdt, int node, uint16_t group);
int fw_channel_commit(struct fw_channel *c, struct fw_channel *bridge);

/*
 * Forward 'msg' ('len' bytes, header first) to domain 'target' (an index)
 * and answer with what it is completed with, 'rsp_max' bytes at most: on
 * this very hart when 'c' is a bridge's source, the bridge's domain is the
 * target and the hart can go there, in which case the answer is
 * mpxy_context_resumed()'s to give later and this returns RPMI_SUCCESS
 * with *resp_len 0; else through the queue, waiting here. 'mm' and
 * 'out_size' are MM_COMMUNICATE's check on the answer.
 */
int fw_forward(struct fw_channel *c, unsigned int target, const void *msg,
	       size_t len, bool mm, uint32_t out_size, uint32_t *buf,
	       unsigned long rsp_max, unsigned long *resp_len);

/* The answer is a status and nothing else. */
long fw_status_only(uint32_t *buf, unsigned long *resp_len, int status);
/* ENABLE_NOTIFICATION: (EVENT_ID, REQ_STATE) -> (STATUS, STATE). */
long fw_enable_notification(struct fw_channel *c, uint32_t *buf,
			    unsigned long len, unsigned long *resp_len,
			    uint32_t event);
/* The next RPMI token of the channel. */
uint16_t fw_token(struct fw_channel *c);

#ifdef CONFIG_MPXY_RPMI_TEE
long tee_service(struct fw_channel *c, uint32_t service, uint32_t *buf,
		 unsigned long len, unsigned long resp_max,
		 unsigned long *resp_len);
/* A TEE channel: a bridge's source with 'bridge', a domain's own without. */
int tee_channel_add(const void *fdt, int node, struct fw_channel *bridge);
/*
 * A TEE group request that went with the hart has its answer: 'req' is
 * its data (the first four words), 'status' what the target said.
 */
void tee_bus_answered(const struct fw_channel *c, uint32_t service,
		      const uint32_t *req, int status);
#endif

#endif
