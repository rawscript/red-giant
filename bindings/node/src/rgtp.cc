/**
 * @file rgtp.cc
 * @brief Node.js N-API binding for RGTP.
 *
 * Matches bindings/node/index.js callback-based async conventions using
 * napi_create_async_work, with full rgtp_config_t parsing, safe handle
 * wrappers (no double-free), and complete rgtp_stats_t reporting.
 */

#include <node_api.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <netdb.h>
#  include <netinet/in.h>
#endif

extern "C" {
#include "rgtp/rgtp.h"
}

/* ── Handle boxes (prevent double-free between close() and GC finalizer) ── */

struct SocketBox {
    rgtp_socket_t* sock;
};

struct SurfaceBox {
    rgtp_surface_t* surface;
};

static void finalize_socket_box(napi_env env, void* data, void* hint)
{
    (void)env; (void)hint;
    SocketBox* box = (SocketBox*)data;
    if (box) {
        if (box->sock) {
            rgtp_socket_destroy(box->sock);
            box->sock = nullptr;
        }
        free(box);
    }
}

static void finalize_surface_box(napi_env env, void* data, void* hint)
{
    (void)env; (void)hint;
    SurfaceBox* box = (SurfaceBox*)data;
    if (box) {
        if (box->surface) {
            rgtp_destroy_surface(box->surface);
            box->surface = nullptr;
        }
        free(box);
    }
}

/* ── Error object helper for callbacks ──────────────────────────────────── */

static napi_value make_err_obj(napi_env env, rgtp_error_t code)
{
    if (code == RGTP_OK) {
        napi_value null_val;
        napi_get_null(env, &null_val);
        return null_val;
    }
    napi_value obj, v_code, v_msg;
    napi_create_object(env, &obj);
    napi_create_int32(env, (int32_t)code, &v_code);
    napi_create_string_utf8(env, rgtp_strerror(code), NAPI_AUTO_LENGTH, &v_msg);
    napi_set_named_property(env, obj, "code", v_code);
    napi_set_named_property(env, obj, "message", v_msg);
    return obj;
}

static napi_value make_err_msg(napi_env env, int32_t code, const char* msg)
{
    napi_value obj, v_code, v_msg;
    napi_create_object(env, &obj);
    napi_create_int32(env, code, &v_code);
    napi_create_string_utf8(env, msg, NAPI_AUTO_LENGTH, &v_msg);
    napi_set_named_property(env, obj, "code", v_code);
    napi_set_named_property(env, obj, "message", v_msg);
    return obj;
}

/* ── Config parser ──────────────────────────────────────────────────────── */

static bool get_prop(napi_env env, napi_value obj, const char* name, napi_value* out)
{
    bool has = false;
    if (napi_has_named_property(env, obj, name, &has) != napi_ok || !has) return false;
    if (napi_get_named_property(env, obj, name, out) != napi_ok) return false;
    napi_valuetype t = napi_undefined;
    napi_typeof(env, *out, &t);
    return (t != napi_undefined && t != napi_null);
}

static void parse_config(napi_env env, napi_value opts, rgtp_config_t* cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    napi_valuetype t = napi_undefined;
    if (!opts || napi_typeof(env, opts, &t) != napi_ok || t != napi_object) return;

    napi_value v;
    int32_t i32 = 0;
    uint32_t u32 = 0;
    bool b = false;

    if (get_prop(env, opts, "port", &v) && napi_get_value_uint32(env, v, &u32) == napi_ok)
        cfg->port = (uint16_t)u32;
    if (get_prop(env, opts, "chunkSize", &v) && napi_get_value_uint32(env, v, &u32) == napi_ok)
        cfg->chunk_size = u32;
    if (get_prop(env, opts, "windowSize", &v) && napi_get_value_uint32(env, v, &u32) == napi_ok)
        cfg->window_size = u32;
    if (get_prop(env, opts, "timeoutMs", &v) && napi_get_value_int32(env, v, &i32) == napi_ok)
        cfg->timeout_ms = i32;
    if (get_prop(env, opts, "fecEnabled", &v) && napi_get_value_bool(env, v, &b) == napi_ok)
        cfg->fec_enabled = b;
    if (get_prop(env, opts, "fecK", &v) && napi_get_value_uint32(env, v, &u32) == napi_ok)
        cfg->fec_k = (uint8_t)u32;
    if (get_prop(env, opts, "fecN", &v) && napi_get_value_uint32(env, v, &u32) == napi_ok)
        cfg->fec_n = (uint8_t)u32;
    if (get_prop(env, opts, "merkleProofs", &v) && napi_get_value_bool(env, v, &b) == napi_ok)
        cfg->merkle_proofs = b;
    if (get_prop(env, opts, "rawEthernet", &v) && napi_get_value_bool(env, v, &b) == napi_ok)
        cfg->raw_ethernet = b;
    if (get_prop(env, opts, "satelliteMode", &v) && napi_get_value_bool(env, v, &b) == napi_ok)
        cfg->satellite_mode = b;
}

/* Keep key bytes in the async work item, never in a V8 Buffer pointer.  The
 * worker may run after JavaScript releases its last reference to that Buffer. */
static bool parse_key(napi_env env, napi_value opts, const char* name,
                      uint8_t storage[RGTP_AEAD_KEY_BYTES], const uint8_t** out)
{
    napi_value value;
    *out = nullptr;
    if (!get_prop(env, opts, name, &value)) return true;
    bool is_buffer = false;
    if (napi_is_buffer(env, value, &is_buffer) != napi_ok || !is_buffer) return false;
    void* data = nullptr;
    size_t len = 0;
    if (napi_get_buffer_info(env, value, &data, &len) != napi_ok ||
        len != RGTP_AEAD_KEY_BYTES) return false;
    memcpy(storage, data, RGTP_AEAD_KEY_BYTES);
    *out = storage;
    return true;
}

/* ── Async work: init(cb) ───────────────────────────────────────────────── */

struct InitWork {
    napi_async_work work;
    napi_ref cb_ref;
    rgtp_error_t err;
};

static void exec_init(napi_env env, void* data) {
    (void)env;
    InitWork* w = (InitWork*)data;
    w->err = rgtp_init();
}

static void done_init(napi_env env, napi_status status, void* data) {
    (void)status;
    InitWork* w = (InitWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);
    napi_value argv[1] = { make_err_obj(env, w->err) };
    napi_call_function(env, global, cb, 1, argv, nullptr);
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_init(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    InitWork* w = (InitWork*)calloc(1, sizeof(InitWork));
    napi_create_reference(env, args[0], 1, &w->cb_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.init", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_init, done_init, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Sync lifecycle & helpers ───────────────────────────────────────────── */

static napi_value js_cleanup(napi_env env, napi_callback_info info) {
    (void)info;
    rgtp_cleanup();
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

static napi_value js_version(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value v;
    napi_create_string_utf8(env, rgtp_version(), NAPI_AUTO_LENGTH, &v);
    return v;
}

static napi_value js_strerror(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int32_t code = 0;
    if (argc >= 1) napi_get_value_int32(env, args[0], &code);
    napi_value v;
    napi_create_string_utf8(env, rgtp_strerror((rgtp_error_t)code), NAPI_AUTO_LENGTH, &v);
    return v;
}

/* ── Socket API ─────────────────────────────────────────────────────────── */

struct SocketCreateWork {
    napi_async_work work;
    napi_ref cb_ref;
    rgtp_config_t cfg;
    rgtp_socket_t* sock;
    rgtp_error_t err;
};

static void exec_socket_create(napi_env env, void* data) {
    (void)env;
    SocketCreateWork* w = (SocketCreateWork*)data;
    w->err = rgtp_socket_create(&w->cfg, &w->sock);
}

static void done_socket_create(napi_env env, napi_status status, void* data) {
    (void)status;
    SocketCreateWork* w = (SocketCreateWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);

    if (w->err != RGTP_OK) {
        napi_value argv[2] = { make_err_obj(env, w->err), nullptr };
        napi_get_null(env, &argv[1]);
        napi_call_function(env, global, cb, 2, argv, nullptr);
    } else {
        SocketBox* box = (SocketBox*)malloc(sizeof(SocketBox));
        box->sock = w->sock;
        napi_value ext, null_val;
        napi_create_external(env, box, finalize_socket_box, nullptr, &ext);
        napi_get_null(env, &null_val);
        napi_value argv[2] = { null_val, ext };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    }

    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_socket_create(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SocketCreateWork* w = (SocketCreateWork*)calloc(1, sizeof(SocketCreateWork));
    parse_config(env, argc >= 1 ? args[0] : nullptr, &w->cfg);
    napi_create_reference(env, args[1], 1, &w->cb_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.socketCreate", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_socket_create, done_socket_create, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

static napi_value js_socket_bound_port(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SocketBox* box = nullptr;
    napi_get_value_external(env, args[0], (void**)&box);
    uint16_t port = 0;
    if (box && box->sock) rgtp_socket_get_port(box->sock, &port);
    napi_value res;
    napi_create_uint32(env, port, &res);
    return res;
}

static napi_value js_socket_destroy(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SocketBox* box = nullptr;
    napi_get_value_external(env, args[0], (void**)&box);
    if (box && box->sock) {
        rgtp_socket_destroy(box->sock);
        box->sock = nullptr;
    }
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Surface sync helpers ───────────────────────────────────────────────── */

static napi_value js_surface_exposure_id(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SurfaceBox* box = nullptr;
    napi_get_value_external(env, args[0], (void**)&box);
    uint8_t id[16] = {0};
    if (box && box->surface) rgtp_get_exposure_id(box->surface, id);
    void* buf_data = nullptr;
    napi_value buf;
    napi_create_buffer_copy(env, 16, id, &buf_data, &buf);
    return buf;
}

static napi_value js_surface_progress(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SurfaceBox* box = nullptr;
    napi_get_value_external(env, args[0], (void**)&box);
    float p = (box && box->surface) ? rgtp_progress(box->surface) : 0.0f;
    napi_value res;
    napi_create_double(env, (double)p, &res);
    return res;
}

static napi_value js_surface_destroy(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value args[1];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    SurfaceBox* box = nullptr;
    napi_get_value_external(env, args[0], (void**)&box);
    if (box && box->surface) {
        rgtp_destroy_surface(box->surface);
        box->surface = nullptr;
    }
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Async work: surfaceGetStats(handle, cb) ────────────────────────────── */

struct StatsWork {
    napi_async_work work;
    napi_ref cb_ref;
    SurfaceBox* box;
    rgtp_stats_t stats;
    rgtp_error_t err;
};

static void exec_stats(napi_env env, void* data) {
    (void)env;
    StatsWork* w = (StatsWork*)data;
    w->err = (w->box && w->box->surface)
             ? rgtp_get_stats(w->box->surface, &w->stats)
             : RGTP_ERR_INVALID_ARG;
}

static void done_stats(napi_env env, napi_status status, void* data) {
    (void)status;
    StatsWork* w = (StatsWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);

    if (w->err != RGTP_OK) {
        napi_value null_val; napi_get_null(env, &null_val);
        napi_value argv[2] = { make_err_obj(env, w->err), null_val };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    } else {
        napi_value obj, null_val;
        napi_create_object(env, &obj);
        napi_get_null(env, &null_val);
#define SET_NUM(k, val) do { napi_value v; napi_create_double(env, (double)(val), &v); napi_set_named_property(env, obj, k, v); } while(0)
        SET_NUM("bytesSent",        w->stats.bytes_sent);
        SET_NUM("bytesReceived",    w->stats.bytes_received);
        SET_NUM("chunksSent",       w->stats.chunks_sent);
        SET_NUM("chunksReceived",   w->stats.chunks_received);
        SET_NUM("authFailures",     w->stats.auth_failures);
        SET_NUM("malformedPackets", w->stats.malformed_packets);
        SET_NUM("fecRecoveries",    w->stats.fec_recoveries);
        SET_NUM("nakSent",          w->stats.nak_sent);
        SET_NUM("packetLossRate",   w->stats.packet_loss_rate);
        SET_NUM("rttUs",            w->stats.rtt_us);
        SET_NUM("pullPressure",     w->stats.pull_pressure);
#undef SET_NUM
        napi_value argv[2] = { null_val, obj };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    }
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_surface_get_stats(napi_env env, napi_callback_info info) {
    size_t argc = 2; napi_value args[2];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    StatsWork* w = (StatsWork*)calloc(1, sizeof(StatsWork));
    napi_get_value_external(env, args[0], (void**)&w->box);
    napi_create_reference(env, args[1], 1, &w->cb_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.surfaceGetStats", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_stats, done_stats, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Async work: expose(sock, data, options, cb) ────────────────────────── */

struct ExposeWork {
    napi_async_work work;
    napi_ref cb_ref;
    napi_ref data_ref;
    SocketBox* sock_box;
    void* data;
    size_t len;
    rgtp_config_t cfg;
    uint8_t aead_key[RGTP_AEAD_KEY_BYTES];
    uint8_t manifest_auth_key[RGTP_AEAD_KEY_BYTES];
    bool config_valid;
    rgtp_surface_t* surface;
    rgtp_error_t err;
};

static void exec_expose(napi_env env, void* data) {
    (void)env;
    ExposeWork* w = (ExposeWork*)data;
    w->err = !w->config_valid ? RGTP_ERR_INVALID_ARG :
             (w->sock_box && w->sock_box->sock)
             ? rgtp_expose(w->sock_box->sock, w->data, w->len, &w->cfg, &w->surface)
             : RGTP_ERR_INVALID_ARG;
}

static void done_expose(napi_env env, napi_status status, void* data) {
    (void)status;
    ExposeWork* w = (ExposeWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);

    if (w->err != RGTP_OK) {
        napi_value null_val; napi_get_null(env, &null_val);
        napi_value argv[2] = { make_err_obj(env, w->err), null_val };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    } else {
        SurfaceBox* box = (SurfaceBox*)malloc(sizeof(SurfaceBox));
        box->surface = w->surface;
        napi_value ext, null_val;
        napi_create_external(env, box, finalize_surface_box, nullptr, &ext);
        napi_get_null(env, &null_val);
        napi_value argv[2] = { null_val, ext };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    }
    napi_delete_reference(env, w->data_ref);
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_expose(napi_env env, napi_callback_info info) {
    size_t argc = 4; napi_value args[4];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    ExposeWork* w = (ExposeWork*)calloc(1, sizeof(ExposeWork));
    napi_get_value_external(env, args[0], (void**)&w->sock_box);
    napi_get_buffer_info(env, args[1], &w->data, &w->len);
    napi_create_reference(env, args[1], 1, &w->data_ref);
    parse_config(env, args[2], &w->cfg);
    w->config_valid = parse_key(env, args[2], "aeadKey", w->aead_key, &w->cfg.aead_key) &&
                      parse_key(env, args[2], "manifestAuthKey", w->manifest_auth_key,
                                &w->cfg.manifest_auth_key);
    napi_create_reference(env, args[3], 1, &w->cb_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.expose", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_expose, done_expose, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Async work: poll(surface, timeoutMs, cb) ───────────────────────────── */

struct PollWork {
    napi_async_work work;
    napi_ref cb_ref;
    SurfaceBox* box;
    int32_t timeout_ms;
    rgtp_error_t err;
};

static void exec_poll(napi_env env, void* data) {
    (void)env;
    PollWork* w = (PollWork*)data;
    w->err = (w->box && w->box->surface)
             ? rgtp_poll(w->box->surface, w->timeout_ms)
             : RGTP_ERR_INVALID_ARG;
}

static void done_poll(napi_env env, napi_status status, void* data) {
    (void)status;
    PollWork* w = (PollWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);
    napi_value argv[1] = { make_err_obj(env, w->err) };
    napi_call_function(env, global, cb, 1, argv, nullptr);
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_poll(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value args[3];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    PollWork* w = (PollWork*)calloc(1, sizeof(PollWork));
    napi_get_value_external(env, args[0], (void**)&w->box);
    napi_get_value_int32(env, args[1], &w->timeout_ms);
    napi_create_reference(env, args[2], 1, &w->cb_ref);
    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.poll", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_poll, done_poll, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Async work: pullStart(sock, host, port, exposureId, opts, cb) ──────── */

struct PullStartWork {
    napi_async_work work;
    napi_ref cb_ref;
    SocketBox* sock_box;
    char host[256];
    uint16_t port;
    uint8_t exposure_id[16];
    rgtp_config_t cfg;
    uint8_t aead_key[RGTP_AEAD_KEY_BYTES];
    uint8_t manifest_auth_key[RGTP_AEAD_KEY_BYTES];
    bool config_valid;
    rgtp_surface_t* surface;
    rgtp_error_t err;
    bool resolve_failed;
};

static void exec_pull_start(napi_env env, void* data) {
    (void)env;
    PullStartWork* w = (PullStartWork*)data;
    if (!w->config_valid || !w->sock_box || !w->sock_box->sock) {
        w->err = RGTP_ERR_INVALID_ARG;
        return;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_family   = AF_UNSPEC;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)w->port);
    struct addrinfo* res = nullptr;
    if (getaddrinfo(w->host, port_str, &hints, &res) != 0 || !res) {
        w->resolve_failed = true;
        w->err = RGTP_ERR_SOCKET;
        return;
    }

    struct sockaddr_storage ss;
    memset(&ss, 0, sizeof(ss));
    memcpy(&ss, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    w->err = rgtp_pull_start(w->sock_box->sock, &ss, w->exposure_id, &w->cfg, &w->surface);
}

static void done_pull_start(napi_env env, napi_status status, void* data) {
    (void)status;
    PullStartWork* w = (PullStartWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);

    if (w->err != RGTP_OK) {
        napi_value null_val; napi_get_null(env, &null_val);
        napi_value err_val = w->resolve_failed
            ? make_err_msg(env, RGTP_ERR_SOCKET, "Failed to resolve host")
            : make_err_obj(env, w->err);
        napi_value argv[2] = { err_val, null_val };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    } else {
        SurfaceBox* box = (SurfaceBox*)malloc(sizeof(SurfaceBox));
        box->surface = w->surface;
        napi_value ext, null_val;
        napi_create_external(env, box, finalize_surface_box, nullptr, &ext);
        napi_get_null(env, &null_val);
        napi_value argv[2] = { null_val, ext };
        napi_call_function(env, global, cb, 2, argv, nullptr);
    }
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_pull_start(napi_env env, napi_callback_info info) {
    size_t argc = 6; napi_value args[6];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    PullStartWork* w = (PullStartWork*)calloc(1, sizeof(PullStartWork));
    napi_get_value_external(env, args[0], (void**)&w->sock_box);
    size_t host_len = 0;
    napi_get_value_string_utf8(env, args[1], w->host, sizeof(w->host), &host_len);
    uint32_t port = 0;
    napi_get_value_uint32(env, args[2], &port);
    w->port = (uint16_t)port;
    void* id_ptr = nullptr; size_t id_len = 0;
    napi_get_buffer_info(env, args[3], &id_ptr, &id_len);
    if (id_ptr && id_len >= 16) memcpy(w->exposure_id, id_ptr, 16);
    parse_config(env, args[4], &w->cfg);
    w->config_valid = parse_key(env, args[4], "aeadKey", w->aead_key, &w->cfg.aead_key) &&
                      parse_key(env, args[4], "manifestAuthKey", w->manifest_auth_key,
                                &w->cfg.manifest_auth_key);
    napi_create_reference(env, args[5], 1, &w->cb_ref);

    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.pullStart", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_pull_start, done_pull_start, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Async work: pullNext(surface, bufSize, cb) ─────────────────────────── */

struct PullNextWork {
    napi_async_work work;
    napi_ref cb_ref;
    SurfaceBox* box;
    uint8_t* buf;
    size_t buf_size;
    size_t received;
    uint32_t chunk_index;
    rgtp_error_t err;
};

static void exec_pull_next(napi_env env, void* data) {
    (void)env;
    PullNextWork* w = (PullNextWork*)data;
    w->err = (w->box && w->box->surface && w->buf)
             ? rgtp_pull_next(w->box->surface, w->buf, w->buf_size, &w->received, &w->chunk_index)
             : RGTP_ERR_INVALID_ARG;
}

static void done_pull_next(napi_env env, napi_status status, void* data) {
    (void)status;
    PullNextWork* w = (PullNextWork*)data;
    napi_value cb, global;
    napi_get_reference_value(env, w->cb_ref, &cb);
    napi_get_global(env, &global);

    if (w->err != RGTP_OK) {
        napi_value null_val, zero;
        napi_get_null(env, &null_val);
        napi_create_uint32(env, 0, &zero);
        napi_value argv[3] = { make_err_obj(env, w->err), null_val, zero };
        napi_call_function(env, global, cb, 3, argv, nullptr);
    } else {
        void* out_ptr = nullptr;
        napi_value out_buf, null_val, idx_val;
        napi_create_buffer_copy(env, w->received, w->buf, &out_ptr, &out_buf);
        napi_get_null(env, &null_val);
        napi_create_uint32(env, w->chunk_index, &idx_val);
        napi_value argv[3] = { null_val, out_buf, idx_val };
        napi_call_function(env, global, cb, 3, argv, nullptr);
    }
    free(w->buf);
    napi_delete_reference(env, w->cb_ref);
    napi_delete_async_work(env, w->work);
    free(w);
}

static napi_value js_pull_next(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value args[3];
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    PullNextWork* w = (PullNextWork*)calloc(1, sizeof(PullNextWork));
    napi_get_value_external(env, args[0], (void**)&w->box);
    uint32_t sz = 65536;
    napi_get_value_uint32(env, args[1], &sz);
    w->buf_size = sz > 0 ? sz : 65536;
    w->buf = (uint8_t*)malloc(w->buf_size);
    napi_create_reference(env, args[2], 1, &w->cb_ref);

    napi_value res_name;
    napi_create_string_utf8(env, "rgtp.pullNext", NAPI_AUTO_LENGTH, &res_name);
    napi_create_async_work(env, nullptr, res_name, exec_pull_next, done_pull_next, w, &w->work);
    napi_queue_async_work(env, w->work);
    napi_value undef; napi_get_undefined(env, &undef); return undef;
}

/* ── Module registration ────────────────────────────────────────────────── */

static napi_value Init(napi_env env, napi_value exports)
{
    napi_property_descriptor props[] = {
        { "init",              nullptr, js_init,                nullptr, nullptr, nullptr, napi_default, nullptr },
        { "cleanup",           nullptr, js_cleanup,             nullptr, nullptr, nullptr, napi_default, nullptr },
        { "version",           nullptr, js_version,             nullptr, nullptr, nullptr, napi_default, nullptr },
        { "strerror",          nullptr, js_strerror,            nullptr, nullptr, nullptr, napi_default, nullptr },
        { "socketCreate",      nullptr, js_socket_create,       nullptr, nullptr, nullptr, napi_default, nullptr },
        { "socketBoundPort",   nullptr, js_socket_bound_port,   nullptr, nullptr, nullptr, napi_default, nullptr },
        { "socketDestroy",     nullptr, js_socket_destroy,      nullptr, nullptr, nullptr, napi_default, nullptr },
        { "surfaceExposureId", nullptr, js_surface_exposure_id, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "surfaceProgress",   nullptr, js_surface_progress,    nullptr, nullptr, nullptr, napi_default, nullptr },
        { "surfaceGetStats",   nullptr, js_surface_get_stats,   nullptr, nullptr, nullptr, napi_default, nullptr },
        { "surfaceDestroy",    nullptr, js_surface_destroy,     nullptr, nullptr, nullptr, napi_default, nullptr },
        { "expose",            nullptr, js_expose,              nullptr, nullptr, nullptr, napi_default, nullptr },
        { "poll",              nullptr, js_poll,                nullptr, nullptr, nullptr, napi_default, nullptr },
        { "pullStart",         nullptr, js_pull_start,          nullptr, nullptr, nullptr, napi_default, nullptr },
        { "pullNext",          nullptr, js_pull_next,           nullptr, nullptr, nullptr, napi_default, nullptr },
    };

    napi_define_properties(env, exports, sizeof(props) / sizeof(props[0]), props);
    return exports;
}

NAPI_MODULE(rgtp, Init)
