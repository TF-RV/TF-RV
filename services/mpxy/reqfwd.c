// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright (c) 2026, The RISC-V Trusted Firmware contributors
 */

/* Queues of messages forwarded between domains, see <reqfwd.h>. */

#include <core/hart.h>
#include <core/trap.h>
#include <atomic.h>
#include <hartmask.h>
#include <domain.h>
#include <heap.h>
#include <ipi.h>
#include <mpxy.h>
#include <reqfwd.h>
#include <rpmi.h>
#include <spinlock.h>
#include <string.h>
#include <timer.h>
#include <util.h>

enum { QUEUED, RETRIEVED, COMPLETED, FAILED };

struct reqfwd_message {
	struct reqfwd_message *next;
	/* atomic once it is COMPLETED or FAILED */
	unsigned long state;
	unsigned int by; /* RETRIEVED: the hart that has it */
	const void *msg;
	size_t msg_len;
	void *rsp;
	size_t rsp_max, rsp_len;
};

struct reqfwd_queue {
	/* the list and the states of its messages */
	unsigned long lock;
	bool served;
	struct reqfwd_message *head, **tail;
	size_t count;
	/* harts of the target domain waiting in reqfwd_wait() */
	struct hartmask waiting;
	/* Who serves it: a channel, or a channel and a bridge. */
	struct {
		void (*notify)(void *arg);
		void *arg;
	} server[2];
};

/* One per domain, from the heap when the first of them gets served. */
static struct reqfwd_queue *queues;

struct reqfwd_queue *reqfwd_queue_of(unsigned int key)
{
	return queues && key < domain_keys() && queues[key].served ?
		       &queues[key] :
		       NULL;
}

struct reqfwd_queue *reqfwd_serve(unsigned int key, void (*notify)(void *arg),
				  void *arg)
{
	struct reqfwd_queue *q = NULL;

	/* Boot time: the channel drivers' probes. */
	if (!queues)
		queues = heap_alloc_array(domain_keys(), sizeof(*queues));
	if (key >= domain_keys())
		return NULL;
	q = &queues[key];
	for (unsigned int i = 0; i < ARRAY_SIZE(q->server); i++) {
		if (q->server[i].notify)
			continue;
		if (!q->served)
			q->tail = &q->head;
		q->server[i].notify = notify;
		q->server[i].arg = arg;
		q->served = true;
		return q;
	}
	return NULL;
}

/* Out of the queue, wherever it is; called with the lock held. */
static void unlink(struct reqfwd_queue *q, struct reqfwd_message *m)
{
	struct reqfwd_message **p = &q->head;

	while (*p && *p != m)
		p = &(*p)->next;
	if (!*p)
		return;
	*p = m->next;
	if (q->tail == &m->next)
		q->tail = p;
	q->count--;
}

int reqfwd_send(struct reqfwd_queue *q, const void *msg, size_t msg_len,
		void *rsp, size_t rsp_max, size_t *rsp_len, uint32_t timeout_us)
{
	struct reqfwd_message m = {
		.state = QUEUED,
		.msg = msg,
		.msg_len = msg_len,
		.rsp = rsp,
		.rsp_max = rsp_max,
	};
	uint64_t until = timer_now() + timer_usecs_to_ticks(timeout_us);
	unsigned long state = 0;
	unsigned int i = 0;
	bool first = false;

	spin_lock(&q->lock);
	first = !q->count++;
	*q->tail = &m;
	q->tail = &m.next;
	/* Harts that wait for one in M-mode: out of their wfi. */
	for_each_hart_in_mask(i, &q->waiting)
		ipi_kick(i);
	spin_unlock(&q->lock);

	/* A domain that works through its queue gets to this one by itself. */
	for (unsigned int s = 0; first && s < ARRAY_SIZE(q->server); s++)
		if (q->server[s].notify)
			q->server[s].notify(q->server[s].arg);

	while ((state = atomic_load_ulong(&m.state)) < COMPLETED) {
		if (timer_available() && timer_now() > until) {
			/*
			 * Gone before the lock goes: a late completion finds
			 * nothing.
			 */
			spin_lock(&q->lock);
			state = m.state;
			if (state < COMPLETED)
				unlink(q, &m);
			spin_unlock(&q->lock);
			if (state < COMPLETED)
				return RPMI_ERR_TIMEOUT;
			break;
		}
		/*
		 * An M-mode wait like any other; and the target may need
		 * telling.
		 */
		ipi_process();
		mpxy_indicate();
		cpu_relax();
	}
	*rsp_len = m.rsp_len;
	return state == COMPLETED ? RPMI_SUCCESS : RPMI_ERR_BAD_RANGE;
}

/* The message 'hart' has, else the oldest nobody has; under the lock. */
static struct reqfwd_message *current_of(struct reqfwd_queue *q,
					 unsigned int hart, bool take)
{
	struct reqfwd_message *free = NULL;

	for (struct reqfwd_message *m = q->head; m; m = m->next) {
		if (m->state == RETRIEVED && m->by == hart)
			return m;
		if (m->state == QUEUED && !free)
			free = m;
	}
	return take ? free : NULL;
}

int reqfwd_retrieve(struct reqfwd_queue *q, unsigned int hart, size_t start,
		    void *buf, size_t max, size_t *returned, size_t *remaining)
{
	struct reqfwd_message *m = NULL;
	int rc = RPMI_SUCCESS;

	spin_lock(&q->lock);
	m = current_of(q, hart, true);
	if (!m) {
		rc = RPMI_ERR_NO_DATA;
	} else if (start >= m->msg_len || (m->state == QUEUED && start)) {
		rc = RPMI_ERR_INVALID_PARAM;
	} else {
		*returned = MIN(m->msg_len - start, max);
		*remaining = m->msg_len - start - *returned;
		if (*returned)
			memcpy(buf, (const char *)m->msg + start, *returned);
		m->state = RETRIEVED;
		m->by = hart;
	}
	spin_unlock(&q->lock);
	return rc;
}

int reqfwd_complete(struct reqfwd_queue *q, unsigned int hart, const void *rsp,
		    size_t rsp_len, size_t *left)
{
	struct reqfwd_message *m = NULL;
	int rc = RPMI_SUCCESS;

	spin_lock(&q->lock);
	m = current_of(q, hart, false);
	if (!m) {
		rc = RPMI_ERR_NO_DATA;
	} else {
		bool fits = rsp_len <= m->rsp_max;

		/*
		 * Out of the queue first: the producer's stack is gone right
		 * after.
		 */
		unlink(q, m);
		if (fits && rsp_len)
			memcpy(m->rsp, rsp, rsp_len);
		m->rsp_len = fits ? rsp_len : 0;
		atomic_store_ulong(&m->state, fits ? COMPLETED : FAILED);
		if (!fits)
			rc = RPMI_ERR_BAD_RANGE;
	}
	*left = q->count;
	spin_unlock(&q->lock);
	return rc;
}

size_t reqfwd_count(struct reqfwd_queue *q)
{
	size_t count = 0;

	spin_lock(&q->lock);
	count = q->count;
	spin_unlock(&q->lock);
	return count;
}

size_t reqfwd_peek(struct reqfwd_queue *q, void *buf, size_t max)
{
	struct reqfwd_message *m = NULL;
	size_t len = 0;

	spin_lock(&q->lock);
	m = current_of(q, ~U(0), true);
	if (m) {
		len = MIN(m->msg_len, max);
		memcpy(buf, m->msg, len);
	}
	spin_unlock(&q->lock);
	return len;
}

/* An interrupt S-mode would take on return: its handler comes first. */
static bool smode_interrupt_pending(const struct trap_regs *regs)
{
	return (regs->mstatus & MSTATUS_SIE) && (csr_read(sip) & csr_read(sie));
}

bool reqfwd_wait(struct reqfwd_queue *q, const struct trap_regs *regs)
{
	unsigned int self = this_hart_index();
	bool got = false;

	for (;;) {
		spin_lock(&q->lock);
		got = current_of(q, self, true);
		if (got || smode_interrupt_pending(regs))
			hartmask_clear(&q->waiting, self);
		else
			hartmask_set(&q->waiting, self);
		spin_unlock(&q->lock);
		if (got || smode_interrupt_pending(regs))
			return got;
		/*
		 * An M-mode wait like any other: the firmware's interrupts are
		 * served, a stop of the domain takes the hart away for good.
		 */
		wfi();
		ipi_process();
		mpxy_indicate();
	}
}
