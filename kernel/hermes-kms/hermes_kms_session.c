// SPDX-License-Identifier: GPL-2.0
/*
 * Output ownership, session tokens and bindings: who may control or
 * capture an output, SESSION_ACCESS, and per-file open and close.
 */

#include "hermes_kms_drv.h"
#include "hermes_kms_trace.h"

/*
 * The account that may connect, disconnect and reconfigure outputs.
 *
 * Every private ioctl is DRM_RENDER_ALLOW, and DRM does not look at the open
 * mode, so the render node's read-only ACL alone would let any account that
 * can open the node claim an idle output: a monitor the desktop compositor
 * then extends onto. Capture stays with the owner and with descriptors that
 * BIND its session token; only taking control of an output is gated here.
 *
 * The open mode is deliberately not part of the test. Hermes opens this node
 * O_RDONLY so O_RDWR GPU probes skip it, and logind recalculates the ACL mask
 * whenever the active session changes, which can briefly leave the seat user
 * a writable entry. FMODE_WRITE therefore says nothing about intent here.
 *
 * An explicit control_uid wins, then the uid a configfs card was created for.
 * With neither, the device keeps the historical behaviour: any opener may
 * claim an idle output. The packaged udev helper sets control_uid to the
 * configured Hermes account. The credentials checked are the opener's, so a
 * descriptor handed to another process keeps the rights it was opened with.
 */
bool hermes_kms_file_may_control(struct hermes_kms_device *hdev,
				 struct drm_file *file)
{
	const struct cred *cred = file->filp->f_cred;
	uid_t raw = READ_ONCE(hdev->control_uid);
	kuid_t controller;

	if (raw != (uid_t)-1)
		controller = make_kuid(&init_user_ns, raw);
	else if (hdev->access_uid)
		controller = make_kuid(&init_user_ns, hdev->access_uid);
	else
		return true;

	if (uid_valid(controller) && uid_eq(cred->fsuid, controller))
		return true;

	return file_ns_capable(file->filp, &init_user_ns, CAP_SYS_ADMIN);
}

/* Caller holds context->lock. Clears the context's binding into @binding. */
void hermes_kms_take_binding_locked(struct hermes_kms_file *context,
				    struct hermes_kms_binding *binding)
{
	hermes_kms_drop_hold(context);
	hermes_kms_events_end(context);
	binding->output = context->bound_output;
	binding->session_id = context->bound_session_id;
	binding->authorization_generation =
		context->bound_authorization_generation;
	binding->slot = context->bound_slot;
	binding->token_generation = context->bound_token_generation;
	context->bound_output = NULL;
	context->bound_session_id = 0;
	context->bound_authorization_generation = 0;
	context->bound_slot = 0;
	context->bound_token_generation = 0;
}

/* Caller holds output->state_lock. Is @binding one of the live session's? */
bool hermes_kms_binding_live_locked(struct hermes_kms_output *output,
				    u64 session_id,
				    u64 authorization_generation,
				    unsigned int slot,
				    u64 token_generation)
{
	return session_id && session_id == output->session_id &&
	       authorization_generation ==
		       atomic64_read(&output->authorization_generation) &&
	       slot < HERMES_KMS_TOKEN_SLOTS &&
	       token_generation ==
		       atomic64_read(&output->tokens[slot].generation);
}

/* Caller holds no output state_lock. */
void
hermes_kms_release_binding(const struct hermes_kms_binding *binding)
{
	struct hermes_kms_output *output = binding->output;

	if (!output)
		return;

	mutex_lock(&output->state_lock);
	/*
	 * Only a binding that is still live is counted. A session change or a
	 * revocation already took it out of bound_count, so decrementing for a
	 * stale binding would wrap it.
	 */
	if (hermes_kms_binding_live_locked(output, binding->session_id,
					   binding->authorization_generation,
					   binding->slot,
					   binding->token_generation) &&
	    !WARN_ON_ONCE(!output->bound_count ||
			  !output->tokens[binding->slot].bound_count)) {
		output->bound_count--;
		output->tokens[binding->slot].bound_count--;
	}
	mutex_unlock(&output->state_lock);
}

void
hermes_kms_reset_acquire_history_locked(struct hermes_kms_file *context)
{
	context->acquire_generation++;
	context->last_acquire_output = NULL;
	context->last_acquire_session_id = 0;
	context->last_acquire_sequence = 0;
}

/* Caller holds both context->lock and output->state_lock. */
bool
hermes_kms_file_has_access_locked(struct hermes_kms_output *output,
				  struct drm_file *file,
				  struct hermes_kms_file *context)
{
	if (output->owner_file == file)
		return true;

	if (hermes_kms_insecure_legacy_unbound_access)
		return true;

	return output->owner_file && context->bound_output == output &&
	       hermes_kms_binding_live_locked(output, context->bound_session_id,
					      context->bound_authorization_generation,
					      context->bound_slot,
					      context->bound_token_generation);
}

/* Caller holds both locks and has checked access. */
void hermes_kms_grant_locked(struct hermes_kms_output *output,
			     struct drm_file *file,
			     struct hermes_kms_file *context,
			     struct hermes_kms_grant *grant)
{
	grant->authorization_generation =
		atomic64_read(&output->authorization_generation);
	grant->token_generation = NULL;
	grant->token_generation_value = 0;
	if (output->owner_file != file && !hermes_kms_insecure_legacy_unbound_access &&
	    context->bound_output == output &&
	    context->bound_slot < HERMES_KMS_TOKEN_SLOTS) {
		grant->token_generation =
			&output->tokens[context->bound_slot].generation;
		grant->token_generation_value = context->bound_token_generation;
	}
}

/* Lockless, for wait conditions; exports call it under state_lock. */
bool hermes_kms_grant_current(struct hermes_kms_output *output,
			      const struct hermes_kms_grant *grant)
{
	return !READ_ONCE(output->hdev->removed) &&
	       atomic64_read(&output->authorization_generation) ==
		       grant->authorization_generation &&
	       (!grant->token_generation ||
		atomic64_read(grant->token_generation) ==
			grant->token_generation_value);
}

/*
 * Return with both locks held, in context -> output order, or an error.
 *
 * Every protected ioctl goes through here, and none of them has a public
 * variant: GET_STATUS is the only call with an unauthenticated path and it
 * takes the CRTC modeset lock as well, so it does its own check inline.
 */
int
hermes_kms_lock_scoped_output(struct hermes_kms_device *hdev,
			      struct drm_file *file,
			      struct hermes_kms_file **context_out,
			      struct hermes_kms_output **output_out)
{
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_output *output;

	if (!context)
		return -EINVAL;

	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	mutex_lock(&output->state_lock);
	/* Already blocked waits see revocation. New ioctls fail in DRM. */
	if (READ_ONCE(hdev->removed) ||
	    !hermes_kms_file_has_access_locked(output, file, context)) {
		mutex_unlock(&output->state_lock);
		mutex_unlock(&context->lock);
		return -EACCES;
	}

	*context_out = context;
	*output_out = output;
	return 0;
}

void
hermes_kms_unlock_scoped_output(struct hermes_kms_file *context,
				struct hermes_kms_output *output)
{
	mutex_unlock(&output->state_lock);
	mutex_unlock(&context->lock);
}

static u64
hermes_kms_next_session_id_locked(struct hermes_kms_output *output)
{
	u64 session_id = output->next_session_id++;

	if (!output->next_session_id)
		output->next_session_id = 1;

	return session_id;
}

/* Caller holds output->state_lock. Forget every token of the session. */
static void hermes_kms_clear_tokens_locked(struct hermes_kms_output *output)
{
	unsigned int i;

	for (i = 0; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		memzero_explicit(output->tokens[i].value,
				 sizeof(output->tokens[i].value));
		output->tokens[i].id = 0;
		output->tokens[i].bound_count = 0;
	}
	output->bound_count = 0;
}

void hermes_kms_clear_owner_locked(struct hermes_kms_output *output)
{
	bool had_authorization = output->owner_file || output->session_id ||
				 output->tokens[0].value[0] ||
				 output->tokens[0].value[1];

	hermes_kms_cancel_holds(output, true, -1);
	if (output->session_id)
		trace_session_revoke(output, HERMES_KMS_REVOKE_SESSION, 0,
				     output->bound_count);
	output->owner_file = NULL;
	output->owner_pid = 0;
	output->session_id = 0;
	hermes_kms_clear_tokens_locked(output);
	if (had_authorization) {
		atomic64_inc(&output->authorization_generation);
		wake_up_interruptible(&output->frame_wait);
	}
}

/* An all-zero token would read as a free slot. */
VISIBLE_IF_TESTED void hermes_kms_new_token_value(u64 value[2])
{
	do {
		get_random_bytes(value, 2 * sizeof(*value));
	} while (!value[0] && !value[1]);
}

/* Caller holds output->state_lock. */
static void hermes_kms_new_token_locked(struct hermes_kms_output *output)
{
	hermes_kms_new_token_value(output->tokens[0].value);
}

/*
 * Caller holds output->state_lock. Drop every binding made with the token in
 * @slot, waking nobody yet, and say how many there were.
 */
VISIBLE_IF_TESTED u32
hermes_kms_revoke_slot_locked(struct hermes_kms_output *output, unsigned int slot)
{
	struct hermes_kms_token *token = &output->tokens[slot];
	u32 dropped = token->bound_count;

	hermes_kms_cancel_holds(output, false, slot);
	output->bound_count -= min(dropped, output->bound_count);
	token->bound_count = 0;
	atomic64_inc(&token->generation);
	return dropped;
}

/* Caller holds output->state_lock. The slot of a live token, or -ENOENT. */
VISIBLE_IF_TESTED int
hermes_kms_token_slot_locked(struct hermes_kms_output *output, u64 token_id)
{
	unsigned int i;

	if (!token_id)
		return 0;
	for (i = 1; i < HERMES_KMS_TOKEN_SLOTS; i++)
		if (output->tokens[i].id == token_id &&
		    (output->tokens[i].value[0] || output->tokens[i].value[1]))
			return i;
	return -ENOENT;
}

/*
 * Caller holds output->state_lock. The slot whose token is @value, or -1.
 * Every live slot is compared, in constant time each.
 */
VISIBLE_IF_TESTED int
hermes_kms_match_token_locked(struct hermes_kms_output *output,
			      const u64 value[2])
{
	int found = -1;
	unsigned int i;

	for (i = 0; i < HERMES_KMS_TOKEN_SLOTS; i++) {
		const struct hermes_kms_token *token = &output->tokens[i];

		if (!token->value[0] && !token->value[1])
			continue;
		if (!crypto_memneq(value, token->value, sizeof(token->value)))
			found = i;
	}
	return found;
}

/* Caller holds output->state_lock. */
void hermes_kms_start_session_locked(struct hermes_kms_output *output,
				     struct drm_file *file)
{
	hermes_kms_clear_tokens_locked(output);
	hermes_kms_new_token_locked(output);
	output->next_token_id = 1;

	output->owner_file = file;
	output->owner_pid = task_tgid_nr(current);
	output->session_id = hermes_kms_next_session_id_locked(output);
	atomic64_inc(&output->authorization_generation);
	trace_session_create(output);
}

/*
 * The owner-only operations: GET_TOKEN, ROTATE_TOKEN, REVOKE_BINDINGS,
 * ISSUE_TOKEN, QUERY_TOKEN and REVOKE_TOKEN, each on the session the calling
 * descriptor owns. The request's fields are already validated.
 */
static int hermes_kms_session_owner_op(struct hermes_kms_device *hdev,
				       struct drm_file *file,
				       struct hermes_kms_file *context,
				       struct drm_hermes_kms_session_access *request)
{
	u32 operation = request->operation;
	struct hermes_kms_output *output;
	u64 token_id = request->token_id;
	u64 token[2] = { 0, 0 };
	u64 bound = 0;
	u64 session_id = 0;
	u32 output_index = 0;
	u32 result = 0;
	int slot = 0;
	int ret = 0;

	mutex_lock(&context->lock);
	output = hermes_kms_output_for_context(hdev, context);
	mutex_lock(&output->state_lock);
	if (output->owner_file != file || !output->session_id) {
		ret = -EACCES;
		goto unlock;
	}

	switch (operation) {
	case HERMES_KMS_SESSION_ACCESS_GET_TOKEN:
		break;
	case HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN:
		/*
		 * Rotating alone stops the old token from granting new binds
		 * while the consumers already running keep their access.
		 */
		hermes_kms_new_token_locked(output);
		break;
	case HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS:
		/*
		 * Revoking has to replace every token as well: bumping the
		 * generation and leaving a token usable would let its holder
		 * bind again immediately, which is not a revocation at all. The
		 * consumer tokens go, and the session token is replaced.
		 */
		trace_session_revoke(output, HERMES_KMS_REVOKE_BINDINGS, 0,
				     output->bound_count);
		hermes_kms_clear_tokens_locked(output);
		hermes_kms_new_token_locked(output);
		hermes_kms_cancel_holds(output, false, -1);
		output->binding_revoke_count++;
		atomic64_inc(&output->authorization_generation);
		result = HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED;
		break;
	case HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN:
		for (slot = 1; slot < HERMES_KMS_TOKEN_SLOTS; slot++)
			if (!output->tokens[slot].value[0] &&
			    !output->tokens[slot].value[1])
				break;
		if (slot == HERMES_KMS_TOKEN_SLOTS) {
			ret = -ENOSPC;
			goto unlock;
		}
		hermes_kms_new_token_value(output->tokens[slot].value);
		output->tokens[slot].id = output->next_token_id++;
		output->tokens[slot].bound_count = 0;
		output->consumer_token_issue_count++;
		token_id = output->tokens[slot].id;
		break;
	case HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN:
		slot = hermes_kms_token_slot_locked(output, token_id);
		if (slot < 0) {
			ret = slot;
			goto unlock;
		}
		bound = output->tokens[slot].bound_count;
		break;
	case HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN:
		/*
		 * Only this token's bindings go. Revoking the session token
		 * replaces it, as REVOKE_BINDINGS would; a consumer token is
		 * retired, and its slot can hold the next one issued.
		 */
		slot = hermes_kms_token_slot_locked(output, token_id);
		if (slot < 0) {
			ret = slot;
			goto unlock;
		}
		bound = hermes_kms_revoke_slot_locked(output, slot);
		trace_session_revoke(output, HERMES_KMS_REVOKE_TOKEN, token_id,
				     bound);
		if (!slot) {
			hermes_kms_new_token_locked(output);
		} else {
			memzero_explicit(output->tokens[slot].value,
					 sizeof(output->tokens[slot].value));
			output->tokens[slot].id = 0;
		}
		output->consumer_token_revoke_count++;
		result = HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED;
		break;
	}

	/* The operations that hand out a token: which one, and what it is. */
	if (operation != HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN &&
	    !(operation == HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN && slot)) {
		token[0] = output->tokens[slot].value[0];
		token[1] = output->tokens[slot].value[1];
		result |= HERMES_KMS_SESSION_ACCESS_RESULT_TOKEN_VALID;
	}
	session_id = output->session_id;
	output_index = output->index;
unlock:
	mutex_unlock(&output->state_lock);
	mutex_unlock(&context->lock);
	if (ret)
		return ret;

	/* Blocked waiters revalidate, and the revoked ones fail with EACCES. */
	if (result & HERMES_KMS_SESSION_ACCESS_RESULT_REVOKED)
		wake_up_interruptible(&output->frame_wait);

	memset(request, 0, sizeof(*request));
	request->token[0] = token[0];
	request->token[1] = token[1];
	request->session_id = session_id;
	request->operation = operation;
	request->output_index = output_index;
	request->token_id = token_id;
	request->bound_count = bound;
	request->result_flags = result;
	memzero_explicit(token, sizeof(token));
	return 0;
}

int hermes_kms_ioctl_session_access(struct drm_device *drm, void *data,
				    struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct drm_hermes_kms_session_access *request = data;
	struct hermes_kms_output *current_output;
	struct hermes_kms_output *old_bound = NULL;
	struct hermes_kms_output *output;
	struct hermes_kms_binding previous;
	bool no_target = !request->token[0] && !request->token[1] &&
			 !request->session_id && !request->output_index;
	u64 token[2];
	u64 token_id = 0;
	u64 session_id;
	u32 operation = request->operation;
	u32 output_index = request->output_index;
	int slot;
	int ret = 0;

	hermes_kms_binding_none(&previous);

	if (!context)
		return -EINVAL;
	/* bound_count is only ever an output. */
	if (request->flags || request->result_flags || request->bound_count ||
	    memchr_inv(request->reserved, 0, sizeof(request->reserved)))
		return -EINVAL;

	switch (operation) {
	case HERMES_KMS_SESSION_ACCESS_GET_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_ROTATE_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_REVOKE_BINDINGS:
	case HERMES_KMS_SESSION_ACCESS_ISSUE_TOKEN:
		if (!no_target || request->token_id)
			return -EINVAL;
		return hermes_kms_session_owner_op(hdev, file, context, request);

	case HERMES_KMS_SESSION_ACCESS_QUERY_TOKEN:
	case HERMES_KMS_SESSION_ACCESS_REVOKE_TOKEN:
		if (!no_target)
			return -EINVAL;
		return hermes_kms_session_owner_op(hdev, file, context, request);

	case HERMES_KMS_SESSION_ACCESS_BIND:
		if (!request->session_id || request->token_id ||
		    (!request->token[0] && !request->token[1]) ||
		    output_index >= hdev->output_count)
			return -EINVAL;
		token[0] = request->token[0];
		token[1] = request->token[1];
		session_id = request->session_id;

		mutex_lock(&context->lock);
		current_output = hermes_kms_output_for_context(hdev, context);
		output = &hdev->outputs[array_index_nospec(output_index,
							   hdev->output_count)];
		if (current_output != output) {
			mutex_lock(&current_output->state_lock);
			if (current_output->owner_file == file)
				ret = -EBUSY;
			mutex_unlock(&current_output->state_lock);
			if (ret)
				goto bind_unlock_context;
		}

		mutex_lock(&output->state_lock);
		slot = -1;
		if (output->owner_file && output->output_enabled &&
		    output->session_id == session_id)
			slot = hermes_kms_match_token_locked(output, token);
		if (slot < 0) {
			output->bind_reject_count++;
			ret = -EACCES;
			goto bind_unlock_output;
		}
		token_id = output->tokens[slot].id;
		/*
		 * The owner is authorized by owning the session. Recording a
		 * binding as well would count it among the consumers in
		 * bound_fd_count, which promises to leave the owner out, so a
		 * valid BIND from the owner succeeds and changes nothing.
		 */
		if (output->owner_file == file)
			goto bind_unlock_output;

		/*
		 * Publish selection and authorization while the verified session is
		 * still locked. This is the BIND linearization point: revocation can
		 * happen wholly before it (and fail) or after it (and invalidate the
		 * recorded generations), never in between validation and
		 * publication.
		 *
		 * The previous binding is only copied out here; releasing it needs
		 * its own output's state_lock, which cannot be taken while this one
		 * is held.
		 */
		hermes_kms_take_binding_locked(context, &previous);
		old_bound = previous.output;
		context->output_index = output_index;
		context->bound_output = output;
		context->bound_session_id = session_id;
		context->bound_authorization_generation =
			atomic64_read(&output->authorization_generation);
		context->bound_slot = slot;
		context->bound_token_generation =
			atomic64_read(&output->tokens[slot].generation);
		output->bound_count++;
		output->tokens[slot].bound_count++;
		output->bind_count++;
		hermes_kms_reset_acquire_history_locked(context);
		atomic64_inc(&context->binding_generation);
bind_unlock_output:
		mutex_unlock(&output->state_lock);
bind_unlock_context:
		mutex_unlock(&context->lock);
		memzero_explicit(token, sizeof(token));
		if (ret)
			return ret;
		hermes_kms_release_binding(&previous);
		/* Wake owner/unbound waiters too; they may have no old_bound. */
		wake_up_interruptible(&current_output->frame_wait);
		if (old_bound && old_bound != current_output)
			wake_up_interruptible(&old_bound->frame_wait);

		memset(request, 0, sizeof(*request));
		request->session_id = session_id;
		request->operation = operation;
		request->output_index = output_index;
		request->token_id = token_id;
		request->result_flags =
			HERMES_KMS_SESSION_ACCESS_RESULT_BOUND;
		return 0;

	case HERMES_KMS_SESSION_ACCESS_UNBIND:
		if (!no_target || request->token_id)
			return -EINVAL;

		mutex_lock(&context->lock);
		current_output = hermes_kms_output_for_context(hdev, context);
		hermes_kms_take_binding_locked(context, &previous);
		old_bound = previous.output;
		output_index = context->output_index;
		hermes_kms_reset_acquire_history_locked(context);
		atomic64_inc(&context->binding_generation);
		mutex_unlock(&context->lock);
		if (old_bound) {
			hermes_kms_release_binding(&previous);
			mutex_lock(&old_bound->state_lock);
			old_bound->unbind_count++;
			mutex_unlock(&old_bound->state_lock);
		}
		/* The owner is authorized without bound_output, but may be waiting. */
		wake_up_interruptible(&current_output->frame_wait);
		if (old_bound && old_bound != current_output)
			wake_up_interruptible(&old_bound->frame_wait);

		memset(request, 0, sizeof(*request));
		request->operation = operation;
		request->output_index = output_index;
		return 0;

	default:
		return -EINVAL;
	}
}

int hermes_kms_open(struct drm_device *drm, struct drm_file *file)
{
	struct hermes_kms_file *context;

	context = kzalloc(sizeof(*context), GFP_KERNEL);
	if (!context)
		return -ENOMEM;

	/* UAPI <= 7 compatibility: an unselected fd controls HERMES-1. */
	mutex_init(&context->lock);
	INIT_LIST_HEAD(&context->hold.link);
	hermes_kms_events_init(context);
	atomic64_set(&context->binding_generation, 1);
	context->output_index = 0;
	file->driver_priv = context;
	return 0;
}

void hermes_kms_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct hermes_kms_device *hdev = to_hermes_kms(drm);
	struct hermes_kms_file *context = file->driver_priv;
	struct hermes_kms_binding binding;
	unsigned int i;

	/*
	 * Nothing else can reach this context any more -- an in-flight ioctl
	 * holds a reference to the file -- so its binding can be taken without
	 * context->lock. Do it before the owner loop, while no state_lock is
	 * held.
	 */
	hermes_kms_binding_none(&binding);
	if (context)
		hermes_kms_take_binding_locked(context, &binding);
	hermes_kms_release_binding(&binding);

	for (i = 0; i < hdev->output_count; i++) {
		struct hermes_kms_output *output = &hdev->outputs[i];
		bool disconnected = false;

		mutex_lock(&output->state_lock);
		if (output->owner_file == file) {
			output->output_transitioning = true;
			output->output_enabled = false;
			hermes_kms_clear_owner_locked(output);
			output->last_disable_ns = ktime_get_ns();
			output->output_disable_count++;
			output->owner_close_disconnect_count++;
			disconnected = true;
		}
		mutex_unlock(&output->state_lock);

		if (!disconnected)
			continue;

		hermes_kms_track_frame(output, NULL, NULL, NULL, false);
		hermes_kms_track_cursor(output, NULL, false);
		wake_up_interruptible(&output->frame_wait);
		wake_up_interruptible(&output->connection_wait);
		hermes_kms_hotplug_event(output, false);
		mutex_lock(&output->state_lock);
		output->output_transitioning = false;
		mutex_unlock(&output->state_lock);
		drm_info(drm,
			 "%s disconnected after owner fd closed\n",
			 output->output_name);
	}

	kfree(file->driver_priv);
	file->driver_priv = NULL;
}
