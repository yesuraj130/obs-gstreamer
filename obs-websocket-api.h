/*
 * obs-websocket C API header (soft-loaded, no link dependency).
 * Compatible with obs-websocket v5 vendor requests/events.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#pragma once

#include <obs.h>
#include <stdbool.h>
#include <util/platform.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *obs_websocket_vendor;

typedef void (*obs_websocket_request_callback_function)(obs_data_t *request_data,
							obs_data_t *response_data,
							void *priv_data);

struct obs_websocket_request_callback {
	obs_websocket_request_callback_function callback;
	void *priv_data;
};

static proc_handler_t *_obs_websocket_ph = NULL;

static inline proc_handler_t *obs_websocket_get_ph(void)
{
	proc_handler_t *global_ph = obs_get_proc_handler();
	if (!global_ph)
		return NULL;

	calldata_t cd = {0};
	proc_handler_call(global_ph, "obs_websocket_api_get_ph", &cd);
	proc_handler_t *ret = (proc_handler_t *)calldata_ptr(&cd, "ph");
	calldata_free(&cd);
	return ret;
}

static inline bool obs_websocket_ensure_ph(void)
{
	if (!_obs_websocket_ph)
		_obs_websocket_ph = obs_websocket_get_ph();
	return _obs_websocket_ph != NULL;
}

static inline bool obs_websocket_vendor_run_simple_proc(obs_websocket_vendor vendor,
							const char *proc_name,
							calldata_t *cd)
{
	if (!vendor || !proc_name || !cd || !obs_websocket_ensure_ph())
		return false;

	calldata_set_ptr(cd, "vendor", vendor);
	proc_handler_call(_obs_websocket_ph, proc_name, cd);
	return calldata_bool(cd, "success");
}

static inline obs_websocket_vendor obs_websocket_register_vendor(const char *vendor_name)
{
	if (!vendor_name || !*vendor_name || !obs_websocket_ensure_ph())
		return NULL;

	calldata_t cd = {0};
	calldata_set_string(&cd, "name", vendor_name);
	proc_handler_call(_obs_websocket_ph, "vendor_register", &cd);
	obs_websocket_vendor ret = calldata_bool(&cd, "success")
		? (obs_websocket_vendor)calldata_ptr(&cd, "vendor")
		: NULL;
	calldata_free(&cd);
	return ret;
}

static inline bool obs_websocket_vendor_register_request(
	obs_websocket_vendor vendor,
	const char *request_type,
	obs_websocket_request_callback_function request_callback,
	void *priv_data)
{
	if (!vendor || !request_type || !request_callback)
		return false;

	struct obs_websocket_request_callback cb = {request_callback, priv_data};
	calldata_t cd = {0};
	calldata_set_string(&cd, "type", request_type);
	calldata_set_ptr(&cd, "callback", &cb);
	bool success = obs_websocket_vendor_run_simple_proc(
		vendor, "vendor_request_register", &cd);
	calldata_free(&cd);
	return success;
}

static inline bool obs_websocket_vendor_emit_event(obs_websocket_vendor vendor,
						   const char *event_name,
						   obs_data_t *event_data)
{
	if (!vendor || !event_name)
		return false;

	calldata_t cd = {0};
	calldata_set_string(&cd, "type", event_name);
	calldata_set_ptr(&cd, "data", (void *)event_data);
	bool success = obs_websocket_vendor_run_simple_proc(
		vendor, "vendor_event_emit", &cd);
	calldata_free(&cd);
	return success;
}

#ifdef __cplusplus
}
#endif
