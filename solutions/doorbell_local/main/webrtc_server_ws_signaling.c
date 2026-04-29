#include <string.h>
#include <stdlib.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "settings.h"
#include "webrtc_server_ws_signaling.h"

typedef struct {
    esp_peer_signaling_cfg_t cfg;
    esp_websocket_client_handle_t ws;
    char *signal_url;
    char video_session_id[96];
    char stream_id[32];
    bool connected;
} server_ws_sig_t;

static const char *TAG = "SRV_WS_SIG";

static void log_ws_error(const char *message, int error_code)
{
    if (error_code != 0) {
        ESP_LOGE(TAG, "%s: 0x%x", message, error_code);
    }
}

static int send_json(server_ws_sig_t *sig, cJSON *json)
{
    if (sig == NULL || sig->ws == NULL || json == NULL) {
        return -1;
    }
    char *payload = cJSON_PrintUnformatted(json);
    if (payload == NULL) {
        return -1;
    }
    int ret = esp_websocket_client_send_text(sig->ws, payload, strlen(payload), portMAX_DELAY);
    free(payload);
    return ret > 0 ? 0 : -1;
}

static int send_video_register(server_ws_sig_t *sig)
{
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) {
        return -1;
    }
    cJSON_AddStringToObject(json, "t", "video_register");
    cJSON_AddStringToObject(json, "endpointId", VIDEO_ENDPOINT_ID);
    cJSON_AddStringToObject(json, "streamId", VIDEO_STREAM_ID);
    cJSON_AddStringToObject(json, "transport", "webrtc");
    cJSON_AddStringToObject(json, "state", "IDLE");
    int ret = send_json(sig, json);
    cJSON_Delete(json);
    return ret;
}

static int send_video_state(server_ws_sig_t *sig, const char *state, const char *reason)
{
    cJSON *json = cJSON_CreateObject();
    if (json == NULL) {
        return -1;
    }
    cJSON_AddStringToObject(json, "t", "video_state");
    cJSON_AddStringToObject(json, "endpointId", VIDEO_ENDPOINT_ID);
    cJSON_AddStringToObject(json, "streamId", sig->stream_id[0] ? sig->stream_id : VIDEO_STREAM_ID);
    if (sig->video_session_id[0]) {
        cJSON_AddStringToObject(json, "videoSessionId", sig->video_session_id);
    }
    cJSON_AddStringToObject(json, "state", state);
    if (reason && reason[0]) {
        cJSON_AddStringToObject(json, "reason", reason);
    }
    int ret = send_json(sig, json);
    cJSON_Delete(json);
    return ret;
}

static void deliver_customized(server_ws_sig_t *sig, const char *text)
{
    if (sig == NULL || text == NULL || sig->cfg.on_msg == NULL) {
        return;
    }
    esp_peer_signaling_msg_t msg = {
        .type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED,
        .data = (uint8_t *)text,
        .size = (int)strlen(text),
    };
    sig->cfg.on_msg(&msg, sig->cfg.ctx);
}

static void deliver_signaling_msg(server_ws_sig_t *sig, esp_peer_signaling_msg_type_t type, const char *text)
{
    if (sig == NULL || sig->cfg.on_msg == NULL) {
        return;
    }
    esp_peer_signaling_msg_t msg = {
        .type = type,
        .data = (uint8_t *)text,
        .size = text ? (int)strlen(text) : 0,
    };
    sig->cfg.on_msg(&msg, sig->cfg.ctx);
}

static void handle_video_signal(server_ws_sig_t *sig, cJSON *root)
{
    cJSON *signal = cJSON_GetObjectItem(root, "signal");
    if (signal == NULL || !cJSON_IsObject(signal)) {
        return;
    }
    cJSON *type = cJSON_GetObjectItem(signal, "type");
    if (type == NULL || !cJSON_IsString(type) || type->valuestring == NULL) {
        return;
    }
    if (strcmp(type->valuestring, "offer") == 0 || strcmp(type->valuestring, "answer") == 0) {
        cJSON *sdp = cJSON_GetObjectItem(signal, "sdp");
        if (sdp && cJSON_IsString(sdp) && sdp->valuestring) {
            deliver_signaling_msg(sig, ESP_PEER_SIGNALING_MSG_SDP, sdp->valuestring);
        }
        return;
    }
    if (strcmp(type->valuestring, "candidate") == 0) {
        cJSON *candidate = cJSON_GetObjectItem(signal, "candidate");
        if (candidate && cJSON_IsString(candidate) && candidate->valuestring) {
            deliver_signaling_msg(sig, ESP_PEER_SIGNALING_MSG_CANDIDATE, candidate->valuestring);
        }
        return;
    }
    if (strcmp(type->valuestring, "bye") == 0) {
        deliver_signaling_msg(sig, ESP_PEER_SIGNALING_MSG_BYE, NULL);
    }
}

static void handle_server_message(server_ws_sig_t *sig, const char *text, int len)
{
    cJSON *root = cJSON_ParseWithLength(text, len);
    if (root == NULL) {
        return;
    }
    cJSON *t = cJSON_GetObjectItem(root, "t");
    if (t == NULL || !cJSON_IsString(t) || t->valuestring == NULL) {
        cJSON_Delete(root);
        return;
    }
    if (strcmp(t->valuestring, "video_start") == 0) {
        cJSON *endpointId = cJSON_GetObjectItem(root, "endpointId");
        if (endpointId && cJSON_IsString(endpointId) && endpointId->valuestring &&
            strcmp(endpointId->valuestring, VIDEO_ENDPOINT_ID) == 0) {
            cJSON *videoSessionId = cJSON_GetObjectItem(root, "videoSessionId");
            cJSON *streamId = cJSON_GetObjectItem(root, "streamId");
            memset(sig->video_session_id, 0, sizeof(sig->video_session_id));
            memset(sig->stream_id, 0, sizeof(sig->stream_id));
            if (videoSessionId && cJSON_IsString(videoSessionId) && videoSessionId->valuestring) {
                strlcpy(sig->video_session_id, videoSessionId->valuestring, sizeof(sig->video_session_id));
            }
            if (streamId && cJSON_IsString(streamId) && streamId->valuestring) {
                strlcpy(sig->stream_id, streamId->valuestring, sizeof(sig->stream_id));
            } else {
                strlcpy(sig->stream_id, VIDEO_STREAM_ID, sizeof(sig->stream_id));
            }
            send_video_state(sig, "SIGNALING", "video_start");
            deliver_customized(sig, "ACCEPT_CALL");
        }
        cJSON_Delete(root);
        return;
    }
    if (strcmp(t->valuestring, "video_stop") == 0) {
        deliver_signaling_msg(sig, ESP_PEER_SIGNALING_MSG_BYE, NULL);
        send_video_state(sig, "STOPPED", "video_stop");
        sig->video_session_id[0] = 0;
        cJSON_Delete(root);
        return;
    }
    if (strcmp(t->valuestring, "video_signal") == 0) {
        handle_video_signal(sig, root);
    }
    cJSON_Delete(root);
}

static void websocket_event_handler(void *ctx, esp_event_base_t base, int32_t event_id, void *event_data)
{
    server_ws_sig_t *sig = (server_ws_sig_t *)ctx;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            sig->connected = true;
            send_video_register(sig);
            if (sig->cfg.on_ice_info) {
                esp_peer_signaling_ice_info_t ice_info = {
                    .is_initiator = true,
                };
                sig->cfg.on_ice_info(&ice_info, sig->cfg.ctx);
            }
            if (sig->cfg.on_connected) {
                sig->cfg.on_connected(sig->cfg.ctx);
            }
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
            sig->connected = false;
            log_ws_error("HTTP status code", data->error_handle.esp_ws_handshake_status_code);
            if (data->error_handle.error_type == WEBSOCKET_ERROR_TYPE_TCP_TRANSPORT) {
                log_ws_error("esp-tls", data->error_handle.esp_tls_last_esp_err);
                log_ws_error("tls stack", data->error_handle.esp_tls_stack_err);
                log_ws_error("socket errno", data->error_handle.esp_transport_sock_errno);
            }
            if (sig->cfg.on_close) {
                sig->cfg.on_close(sig->cfg.ctx);
            }
            break;
        case WEBSOCKET_EVENT_DATA:
            handle_server_message(sig, data->data_ptr, data->data_len);
            break;
        case WEBSOCKET_EVENT_ERROR:
            log_ws_error("HTTP status code", data->error_handle.esp_ws_handshake_status_code);
            break;
        default:
            break;
    }
}

static int server_ws_signal_start(esp_peer_signaling_cfg_t *cfg, esp_peer_signaling_handle_t *h)
{
    if (cfg == NULL || h == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    server_ws_sig_t *sig = calloc(1, sizeof(server_ws_sig_t));
    if (sig == NULL) {
        return ESP_PEER_ERR_NO_MEM;
    }
    sig->cfg = *cfg;
    strlcpy(sig->stream_id, VIDEO_STREAM_ID, sizeof(sig->stream_id));
    const char *url = (cfg->signal_url && cfg->signal_url[0]) ? cfg->signal_url : SIGNALING_WS_URL;
    sig->signal_url = strdup(url);
    if (sig->signal_url == NULL) {
        free(sig);
        return ESP_PEER_ERR_NO_MEM;
    }

    esp_websocket_client_config_t ws_cfg = {
        .uri = sig->signal_url,
        .reconnect_timeout_ms = 10000,
        .network_timeout_ms = 10000,
        .buffer_size = 8 * 1024,
    };
    sig->ws = esp_websocket_client_init(&ws_cfg);
    if (sig->ws == NULL) {
        free(sig->signal_url);
        free(sig);
        return ESP_PEER_ERR_NO_MEM;
    }
    esp_websocket_register_events(sig->ws, WEBSOCKET_EVENT_ANY, websocket_event_handler, sig);
    int ret = esp_websocket_client_start(sig->ws);
    if (ret != ESP_OK) {
        esp_websocket_client_destroy(sig->ws);
        free(sig->signal_url);
        free(sig);
        return ret;
    }
    *h = sig;
    return ESP_PEER_ERR_NONE;
}

static int server_ws_signal_send_msg(esp_peer_signaling_handle_t h, esp_peer_signaling_msg_t *msg)
{
    server_ws_sig_t *sig = (server_ws_sig_t *)h;
    if (sig == NULL || msg == NULL || sig->ws == NULL || sig->video_session_id[0] == 0) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    cJSON *json = cJSON_CreateObject();
    cJSON *signal = cJSON_CreateObject();
    if (json == NULL || signal == NULL) {
        cJSON_Delete(json);
        cJSON_Delete(signal);
        return ESP_PEER_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(json, "t", "video_signal");
    cJSON_AddStringToObject(json, "endpointId", VIDEO_ENDPOINT_ID);
    cJSON_AddStringToObject(json, "streamId", sig->stream_id[0] ? sig->stream_id : VIDEO_STREAM_ID);
    cJSON_AddStringToObject(json, "videoSessionId", sig->video_session_id);
    cJSON_AddStringToObject(json, "role", "endpoint");

    switch (msg->type) {
        case ESP_PEER_SIGNALING_MSG_SDP:
            cJSON_AddStringToObject(signal, "type", "offer");
            cJSON_AddStringToObject(signal, "sdp", (char *)msg->data);
            break;
        case ESP_PEER_SIGNALING_MSG_CANDIDATE:
            cJSON_AddStringToObject(signal, "type", "candidate");
            cJSON_AddStringToObject(signal, "candidate", (char *)msg->data);
            break;
        case ESP_PEER_SIGNALING_MSG_BYE:
            cJSON_AddStringToObject(signal, "type", "bye");
            break;
        case ESP_PEER_SIGNALING_MSG_CUSTOMIZED:
            cJSON_AddStringToObject(signal, "type", "customized");
            cJSON_AddStringToObject(signal, "data", (char *)msg->data);
            break;
        default:
            cJSON_Delete(signal);
            cJSON_Delete(json);
            return 0;
    }
    cJSON_AddItemToObject(json, "signal", signal);
    int ret = send_json(sig, json);
    cJSON_Delete(json);
    return ret;
}

static int server_ws_signal_stop(esp_peer_signaling_handle_t h)
{
    server_ws_sig_t *sig = (server_ws_sig_t *)h;
    if (sig == NULL) {
        return ESP_PEER_ERR_INVALID_ARG;
    }
    if (sig->ws) {
        if (sig->connected) {
            send_video_state(sig, "STOPPED", "signaling_stop");
        }
        esp_websocket_client_stop(sig->ws);
        esp_websocket_client_destroy(sig->ws);
    }
    free(sig->signal_url);
    free(sig);
    return ESP_PEER_ERR_NONE;
}

const esp_peer_signaling_impl_t *esp_signaling_get_server_ws_impl(void)
{
    static const esp_peer_signaling_impl_t impl = {
        .start = server_ws_signal_start,
        .send_msg = server_ws_signal_send_msg,
        .stop = server_ws_signal_stop,
    };
    return &impl;
}
