/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Tracepoints (events/hermes_kms in tracefs): the life of a frame from commit
 * to release, next to the compositor's and the GPU's own events.
 *
 * An output is named by its card number, as in /dev/dri/cardN, and its index on
 * that card. Session and token ids are the counters the UAPI reports; token
 * values never appear here.
 */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM hermes_kms

#if !defined(HERMES_KMS_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define HERMES_KMS_TRACE_H

#include <linux/dma-buf.h>
#include <linux/tracepoint.h>

#include "hermes_kms_drv.h"

TRACE_DEFINE_ENUM(HERMES_KMS_RELEASED);
TRACE_DEFINE_ENUM(HERMES_KMS_RELEASE_EXPIRED);
TRACE_DEFINE_ENUM(HERMES_KMS_RELEASE_CANCELLED);
TRACE_DEFINE_ENUM(HERMES_KMS_REVOKE_SESSION);
TRACE_DEFINE_ENUM(HERMES_KMS_REVOKE_BINDINGS);
TRACE_DEFINE_ENUM(HERMES_KMS_REVOKE_TOKEN);

/* A frame became visible to capture, or with fb=0, the output went dark. */
TRACE_EVENT(frame_commit,
	TP_PROTO(const struct hermes_kms_output *output, u64 sequence,
		 const struct hermes_kms_damage *damage),
	TP_ARGS(output, sequence, damage),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, sequence)
		__field(u64, modifier)
		__field(u32, fb)
		__field(u32, width)
		__field(u32, height)
		__field(u32, format)
		__field(int, damage_rects)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->sequence = sequence;
		__entry->modifier = output->framebuffer_modifier;
		__entry->fb = output->framebuffer_id;
		__entry->width = output->framebuffer_width;
		__entry->height = output->framebuffer_height;
		__entry->format = output->framebuffer_format;
		__entry->damage_rects = damage ? (int)damage->count : -1;
	),
	TP_printk("card=%u output=%u sequence=%llu fb=%u size=%ux%u format=0x%08x modifier=0x%llx damage_rects=%d%s",
		  __entry->card, __entry->output, __entry->sequence,
		  __entry->fb, __entry->width, __entry->height,
		  __entry->format, __entry->modifier, __entry->damage_rects,
		  __entry->fb && __entry->damage_rects < 0 ? " (whole frame)" : "")
);

/* ACQUIRE_FRAME found a frame: how old it was, and what the ioctl returned. */
TRACE_EVENT(frame_acquire,
	TP_PROTO(const struct hermes_kms_output *output, u64 sequence,
		 u64 age_ns, u64 request, u64 hold_id, int ret),
	TP_ARGS(output, sequence, age_ns, request, hold_id, ret),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, sequence)
		__field(u64, age_ns)
		__field(u64, request)
		__field(u64, hold_id)
		__field(int, ret)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->sequence = sequence;
		__entry->age_ns = age_ns;
		__entry->request = request;
		__entry->hold_id = hold_id;
		__entry->ret = ret;
	),
	TP_printk("card=%u output=%u sequence=%llu age_ns=%llu request=%s hold=%llu ret=%d",
		  __entry->card, __entry->output, __entry->sequence,
		  __entry->age_ns,
		  __print_flags(__entry->request, "|",
				{ HERMES_KMS_FRAME_REQUEST_DMABUF, "dmabuf" },
				{ HERMES_KMS_FRAME_REQUEST_SYNC_FILE, "sync_file" },
				{ HERMES_KMS_FRAME_REQUEST_HOLD, "hold" }),
		  __entry->hold_id, __entry->ret)
);

/*
 * A frame or cursor plane was handed out as a DMA-BUF. inode is the one in the
 * consumer's /proc/PID/fdinfo and in /sys/kernel/debug/dma_buf/bufinfo. cached
 * means the consumer can have it already; the driver made no new DMA-BUF.
 */
TRACE_EVENT(buffer_export,
	TP_PROTO(const struct hermes_kms_output *output, u32 fb,
		 unsigned int plane, bool cursor, bool cached,
		 const struct dma_buf *dmabuf),
	TP_ARGS(output, fb, plane, cursor, cached, dmabuf),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u32, fb)
		__field(u32, plane)
		__field(u64, inode)
		__field(u64, size)
		__field(bool, cursor)
		__field(bool, cached)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->fb = fb;
		__entry->plane = plane;
		__entry->inode = file_inode(dmabuf->file)->i_ino;
		__entry->size = dmabuf->size;
		__entry->cursor = cursor;
		__entry->cached = cached;
	),
	TP_printk("card=%u output=%u fb=%u plane=%u inode=%llu size=%llu cursor=%d cached=%d",
		  __entry->card, __entry->output, __entry->fb, __entry->plane,
		  __entry->inode, __entry->size, __entry->cursor,
		  __entry->cached)
);

/* A frame held with REQUEST_HOLD is no longer held. */
TRACE_EVENT(buffer_release,
	TP_PROTO(const struct hermes_kms_output *output, u64 sequence,
		 u64 hold_id, enum hermes_kms_release_reason reason),
	TP_ARGS(output, sequence, hold_id, reason),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, sequence)
		__field(u64, hold_id)
		__field(int, reason)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->sequence = sequence;
		__entry->hold_id = hold_id;
		__entry->reason = reason;
	),
	TP_printk("card=%u output=%u sequence=%llu hold=%llu reason=%s",
		  __entry->card, __entry->output, __entry->sequence,
		  __entry->hold_id,
		  __print_symbolic(__entry->reason,
				   { HERMES_KMS_RELEASED, "released" },
				   { HERMES_KMS_RELEASE_EXPIRED, "expired" },
				   { HERMES_KMS_RELEASE_CANCELLED, "cancelled" }))
);

TRACE_EVENT(session_create,
	TP_PROTO(const struct hermes_kms_output *output),
	TP_ARGS(output),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, session_id)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->session_id = output->session_id;
	),
	TP_printk("card=%u output=%u session=%llu",
		  __entry->card, __entry->output, __entry->session_id)
);

/*
 * Consumers lost their access: all of them because the session ended or its
 * owner revoked every binding, or those of one token. token 0 is the session
 * token.
 */
TRACE_EVENT(session_revoke,
	TP_PROTO(const struct hermes_kms_output *output,
		 enum hermes_kms_revoke_scope scope, u64 token_id, u32 bound),
	TP_ARGS(output, scope, token_id, bound),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, session_id)
		__field(u64, token_id)
		__field(u32, bound)
		__field(int, scope)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->session_id = output->session_id;
		__entry->token_id = token_id;
		__entry->bound = bound;
		__entry->scope = scope;
	),
	TP_printk("card=%u output=%u session=%llu scope=%s token=%llu bound=%u",
		  __entry->card, __entry->output, __entry->session_id,
		  __print_symbolic(__entry->scope,
				   { HERMES_KMS_REVOKE_SESSION, "session" },
				   { HERMES_KMS_REVOKE_BINDINGS, "bindings" },
				   { HERMES_KMS_REVOKE_TOKEN, "token" }),
		  __entry->token_id, __entry->bound)
);

/* The software vblank fired late enough to skip missed whole periods. */
TRACE_EVENT(vblank_overrun,
	TP_PROTO(const struct hermes_kms_output *output, u64 missed,
		 u64 period_ns),
	TP_ARGS(output, missed, period_ns),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u64, missed)
		__field(u64, period_ns)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->missed = missed;
		__entry->period_ns = period_ns;
	),
	TP_printk("card=%u output=%u missed=%llu period_ns=%llu",
		  __entry->card, __entry->output, __entry->missed,
		  __entry->period_ns)
);

/* A writeback job copied the composed picture into fb, or failed. */
TRACE_EVENT(writeback,
	TP_PROTO(const struct hermes_kms_output *output,
		 const struct drm_framebuffer *fb, u64 duration_ns, int error),
	TP_ARGS(output, fb, duration_ns, error),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u32, fb)
		__field(u32, width)
		__field(u32, height)
		__field(u32, format)
		__field(u64, duration_ns)
		__field(int, error)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->fb = fb->base.id;
		__entry->width = fb->width;
		__entry->height = fb->height;
		__entry->format = fb->format->format;
		__entry->duration_ns = duration_ns;
		__entry->error = error;
	),
	TP_printk("card=%u output=%u fb=%u size=%ux%u format=0x%08x duration_ns=%llu error=%d",
		  __entry->card, __entry->output, __entry->fb, __entry->width,
		  __entry->height, __entry->format, __entry->duration_ns,
		  __entry->error)
);

/* The output connected or disconnected. sent: userspace got a uevent. */
TRACE_EVENT(output_hotplug,
	TP_PROTO(const struct hermes_kms_output *output, bool sent),
	TP_ARGS(output, sent),
	TP_STRUCT__entry(
		__field(u32, card)
		__field(u32, output)
		__field(u32, width)
		__field(u32, height)
		__field(u32, refresh_millihz)
		__field(bool, connected)
		__field(bool, sent)
	),
	TP_fast_assign(
		__entry->card = output->hdev->drm.primary->index;
		__entry->output = output->index;
		__entry->width = output->requested_width;
		__entry->height = output->requested_height;
		__entry->refresh_millihz = output->requested_refresh_millihz;
		__entry->connected = output->output_enabled;
		__entry->sent = sent;
	),
	TP_printk("card=%u output=%u connected=%d mode=%ux%u@%u sent=%d",
		  __entry->card, __entry->output, __entry->connected,
		  __entry->width, __entry->height, __entry->refresh_millihz,
		  __entry->sent)
);

#endif /* HERMES_KMS_TRACE_H */

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE hermes_kms_trace
#include <trace/define_trace.h>
