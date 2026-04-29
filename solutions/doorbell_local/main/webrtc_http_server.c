/* WebRTC HTTPS server signaling

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_http_server.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "cJSON.h"
#include "esp_peer_signaling.h"
#include "webrtc_http_server.h"
#include "media_lib_socket.h"

#define MAX_CONTENT_LEN          (16 * 1024)
#define MAX_SIGNALING_QUEUE_SIZE 10
#define OTA_UPLOAD_BUF_SIZE      4096

static const char *TAG = "WEBRTC_HTTP";

static httpd_handle_t server = NULL;
static QueueHandle_t signaling_queue = NULL;
static esp_peer_signaling_cfg_t sig_cfg = { 0 };
static bool event_stream_connected = false;
static bool event_stream_stopping  = false;
static httpd_req_t *event_stream_req = NULL;

static const char ota_page_html[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<title>ESP32-P4 OTA</title>"
    "<style>body{font:16px sans-serif;max-width:760px;margin:40px auto;padding:0 16px}"
    "button,input{font:inherit;margin:8px 0}pre{background:#111;color:#ddd;padding:12px;white-space:pre-wrap}"
    "</style></head><body><h1>ESP32-P4 OTA</h1>"
    "<p>Upload a firmware <code>.bin</code> built for this partition layout.</p>"
    "<input id='fw' type='file' accept='.bin,application/octet-stream'><br>"
    "<button id='go'>Upload And Reboot</button>"
    "<pre id='log'></pre>"
    "<script>"
    "const log=(m)=>document.getElementById('log').textContent+=m+'\\n';"
    "document.getElementById('go').onclick=async()=>{"
    "const f=document.getElementById('fw').files[0];"
    "if(!f){log('Select firmware .bin first');return;}"
    "log('Uploading '+f.name+' ('+f.size+' bytes)...');"
    "const r=await fetch('/ota/upload',{method:'POST',headers:{'Content-Type':'application/octet-stream','X-Filename':f.name},body:f});"
    "const t=await r.text();"
    "log('HTTP '+r.status);log(t);"
    "if(r.ok){log('Device should reboot in a few seconds.');}"
    "};"
    "</script></body></html>";

static void ota_reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

static esp_err_t ota_page_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, ota_page_html, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t ota_status_get_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }
    const esp_app_desc_t *desc = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON_AddStringToObject(root, "project", desc->project_name);
    cJSON_AddStringToObject(root, "version", desc->version);
    cJSON_AddStringToObject(root, "compile_time", desc->time);
    cJSON_AddStringToObject(root, "compile_date", desc->date);
    if (running) {
        cJSON_AddNumberToObject(root, "running_address", running->address);
        cJSON_AddNumberToObject(root, "running_size", running->size);
        cJSON_AddStringToObject(root, "running_label", running->label);
    }
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON error");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json);
    free(json);
    return ret;
}

static esp_err_t ota_upload_post_handler(httpd_req_t *req)
{
    esp_ota_handle_t ota_handle = 0;
    esp_err_t ret = ESP_FAIL;
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }
    ret = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
        return ret;
    }

    uint8_t *buf = malloc(OTA_UPLOAD_BUF_SIZE);
    if (buf == NULL) {
        esp_ota_abort(ota_handle);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_ERR_NO_MEM;
    }

    int remaining = req->content_len;
    while (remaining > 0) {
        int chunk = remaining > OTA_UPLOAD_BUF_SIZE ? OTA_UPLOAD_BUF_SIZE : remaining;
        int received = httpd_req_recv(req, (char *)buf, chunk);
        if (received == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (received <= 0) {
            ESP_LOGE(TAG, "OTA recv failed: %d", received);
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload failed");
            return ESP_FAIL;
        }
        ret = esp_ota_write(ota_handle, buf, received);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(ret));
            free(buf);
            esp_ota_abort(ota_handle);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write failed");
            return ret;
        }
        remaining -= received;
    }
    free(buf);

    ret = esp_ota_end(ota_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA image invalid");
        return ret;
    }
    ret = esp_ota_set_boot_partition(update_partition);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(ret));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Set boot partition failed");
        return ret;
    }
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "OTA update accepted. Rebooting.");
    xTaskCreate(ota_reboot_task, "ota_reboot", 3072, NULL, 5, NULL);
    return ESP_OK;
}

static int send_event_stream_msg(httpd_req_t *req, char *data)
{
    int len = strlen(data) + strlen("data: ") + strlen("\n\n") + 1;
    char *buf = malloc(len);
    if (buf == NULL) {
        return -1;
    }
    len = snprintf(buf, len, "data: %s\n\n", data);
    int ret = httpd_resp_send_chunk(req, buf, len);
    free(buf);
    return ret;
}

static void signaling_msg_send_task(void *arg)
{
    uint32_t hear_beat = esp_timer_get_time() / 1000;
    while (!event_stream_stopping) {
        char *msg = NULL;
        int ret = 0;
        if (xQueueReceive(signaling_queue, &msg, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (msg) {
                printf("Received %s\n", msg);
                ret = send_event_stream_msg(event_stream_req, msg);
                free(msg);
                if (ret != 0) {
                    break;
                }
            }
        }
        // Send heart beat to check peer disappered or not
        if (esp_timer_get_time() / 1000 - hear_beat > 5000) {
            hear_beat = esp_timer_get_time() / 1000;
            ret = send_event_stream_msg(event_stream_req, "{\"type\":\"heartbeat\"}");
            if (ret != 0) {
                ESP_LOGE(TAG, "Failed to send heartbeat ret %d", ret);
                break;
            }
        }
    }
    httpd_req_async_handler_complete(event_stream_req);
    event_stream_req = NULL;
    event_stream_connected = false;
    event_stream_stopping = false;
    ESP_LOGI(TAG, "Event Stream hdlr Quit");
    vTaskDelete(NULL);
}

// Handler for GET /webrtc/signal
static esp_err_t webrtc_signal_get_handler(httpd_req_t *req)
{
    // Set headers for Server-Sent Events
    httpd_resp_set_type(req, "text/event-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "keep-alive");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (event_stream_connected) {
        // Send initial connection message
        send_event_stream_msg(req, "{\"error\":\"Only allow one listener\"}");
        return 0;
    }
    send_event_stream_msg(req, "{\"type\":\"connected\"}");
    event_stream_connected = true;
    httpd_req_async_handler_begin(req, &event_stream_req);
    if (event_stream_req) {
        // Keep the connection open for SSE and process messages from queue
        xTaskCreate(signaling_msg_send_task, "signal_hdlr", 4096, NULL, 5, NULL);
    }

    return ESP_OK;
}

// Handler for POST /webrtc/signal
static esp_err_t webrtc_signal_post_handler(httpd_req_t *req)
{
    printf("Get post request\n");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "POST, OPTIONS");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    printf("Request length %d\n", req->content_len);

    // Handle OPTIONS request
    if (req->method == HTTP_OPTIONS) {
        httpd_resp_send(req, NULL, 0);
        return ESP_OK;
    }
    if (req->content_len > MAX_CONTENT_LEN) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Content too long");
        return ESP_OK;
    }
    char *buf = malloc(req->content_len + 1);
    if (buf == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No memory");
        return ESP_OK;
    }

    int ret = ESP_OK;
    cJSON *root = NULL;

    int readed = 0;
    while (readed < req->content_len) {
        ret = httpd_req_recv(req, buf + readed, req->content_len - readed);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            ret = ESP_FAIL;
            goto _exit;
        }
        readed += ret;
    }
    buf[readed] = '\0';

    printf("Get post %s\n", buf);
    ret = ESP_OK;
    // Parse JSON message
    root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        ret = ESP_FAIL;
        goto _exit;
    }

    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!type || !type->valuestring) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing type");
        ret = ESP_FAIL;
        goto _exit;
    }

    esp_peer_signaling_msg_t msg = { 0 };

    if (strcmp(type->valuestring, "offer") == 0) {
        cJSON *sdp = cJSON_GetObjectItem(root, "sdp");
        if (!sdp || !sdp->valuestring) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing SDP");
            ret = ESP_FAIL;
            goto _exit;
        }
        msg.type = ESP_PEER_SIGNALING_MSG_SDP;
        msg.data = (uint8_t *)sdp->valuestring;
        msg.size = strlen(sdp->valuestring);
    } else if (strcmp(type->valuestring, "answer") == 0) {
        cJSON *sdp = cJSON_GetObjectItem(root, "sdp");
        if (!sdp || !sdp->valuestring) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing SDP");
            ret = ESP_FAIL;
            goto _exit;
        }
        msg.type = ESP_PEER_SIGNALING_MSG_SDP;
        msg.data = (uint8_t *)sdp->valuestring;
        msg.size = strlen(sdp->valuestring);

        // Extract ICE candidates from SDP and send them separately
        char *sdp_str = strdup(sdp->valuestring);
        if (sdp_str) {
            char *line = strtok(sdp_str, "\r\n");
            while (line != NULL) {
                if (strncmp(line, "a=candidate:", 11) == 0) {
                    esp_peer_signaling_msg_t candidate_msg = { 0 };
                    candidate_msg.type = ESP_PEER_SIGNALING_MSG_CANDIDATE;
                    candidate_msg.data = (uint8_t *)line;
                    candidate_msg.size = strlen(line);

                    // Send candidate to peer
                    sig_cfg.on_msg(&candidate_msg, sig_cfg.ctx);
                }
                line = strtok(NULL, "\r\n");
            }
            free(sdp_str);
        }
    } else if (strcmp(type->valuestring, "candidate") == 0) {
        cJSON *candidate = cJSON_GetObjectItem(root, "candidate");
        if (!candidate || !candidate->valuestring) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing candidate string");
            ret = ESP_FAIL;
            goto _exit;
        }
        msg.type = ESP_PEER_SIGNALING_MSG_CANDIDATE;
        msg.data = (uint8_t *)candidate->valuestring;
        msg.size = strlen(candidate->valuestring);
    } else if (strcmp(type->valuestring, "bye") == 0) {
        msg.type = ESP_PEER_SIGNALING_MSG_BYE;
    } else if (strcmp(type->valuestring, "customized") == 0) {
        cJSON *data = cJSON_GetObjectItem(root, "data");
        if (!data || !data->valuestring) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing data for customized message");
            ret = ESP_FAIL;
            goto _exit;
        }
        msg.type = ESP_PEER_SIGNALING_MSG_CUSTOMIZED;
        msg.data = (uint8_t *)data->valuestring;
        msg.size = strlen(data->valuestring);
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown message type");
        ret = ESP_FAIL;
        goto _exit;
    }
    if (msg.type) {
        // Notify for received message
        sig_cfg.on_msg(&msg, sig_cfg.ctx);
    }
    httpd_resp_sendstr(req, "OK");
_exit:
    free(buf);
    cJSON_Delete(root);
    return ret;
}

// Handler for GET /webrtc/test
static esp_err_t webrtc_test_get_handler(httpd_req_t *req)
{
    extern const unsigned char webrtc_test_html_start[] asm("_binary_webrtc_test_html_start");
    extern const unsigned char webrtc_test_html_end[] asm("_binary_webrtc_test_html_end");
    const size_t webrtc_test_html_size = (webrtc_test_html_end - webrtc_test_html_start);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)webrtc_test_html_start, webrtc_test_html_size);
    return ESP_OK;
}

// Handler for GET /webrtc/ring.aac
static esp_err_t webrtc_ring_get_handler(httpd_req_t *req)
{
    extern const unsigned char ring_aac_start[] asm("_binary_ring_aac_start");
    extern const unsigned char ring_aac_end[] asm("_binary_ring_aac_end");
    const size_t ring_aac_size = (ring_aac_end - ring_aac_start);

    httpd_resp_set_type(req, "audio/aac");
    httpd_resp_send(req, (const char *)ring_aac_start, ring_aac_size);
    return ESP_OK;
}

// Initialize HTTP server
static esp_err_t init_http_server(void)
{
    httpd_ssl_config_t conf = HTTPD_SSL_CONFIG_DEFAULT();
    conf.httpd.max_uri_handlers = 16;
    conf.httpd.stack_size = 8192;
    conf.httpd.lru_purge_enable = true;
    conf.httpd.recv_wait_timeout = 5;
    conf.httpd.send_wait_timeout = 5;
    conf.httpd.max_resp_headers = 8;

    extern const unsigned char servercert_start[] asm("_binary_servercert_pem_start");
    extern const unsigned char servercert_end[] asm("_binary_servercert_pem_end");
    conf.servercert = servercert_start;
    conf.servercert_len = servercert_end - servercert_start;

    extern const unsigned char prvtkey_pem_start[] asm("_binary_prvtkey_pem_start");
    extern const unsigned char prvtkey_pem_end[] asm("_binary_prvtkey_pem_end");
    conf.prvtkey_pem = prvtkey_pem_start;
    conf.prvtkey_len = prvtkey_pem_end - prvtkey_pem_start;

    esp_err_t ret = httpd_ssl_start(&server, &conf);
    if (ESP_OK != ret) {
        ESP_LOGI(TAG, "Error starting server!");
        return -1;
    }

    // Register URI handlers
    httpd_uri_t webrtc_signal_get = {
        .uri = "/webrtc/signal",
        .method = HTTP_GET,
        .handler = webrtc_signal_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &webrtc_signal_get);

    httpd_uri_t webrtc_signal_post = {
        .uri = "/webrtc/signal/post",
        .method = HTTP_POST,
        .handler = webrtc_signal_post_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &webrtc_signal_post);

    httpd_uri_t webrtc_test = {
        .uri = "/webrtc/test",
        .method = HTTP_GET,
        .handler = webrtc_test_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &webrtc_test);

    httpd_uri_t webrtc_ring = {
        .uri = "/webrtc/ring.aac",
        .method = HTTP_GET,
        .handler = webrtc_ring_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &webrtc_ring);

    httpd_uri_t ota_page = {
        .uri = "/ota",
        .method = HTTP_GET,
        .handler = ota_page_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &ota_page);

    httpd_uri_t ota_status = {
        .uri = "/ota/status",
        .method = HTTP_GET,
        .handler = ota_status_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &ota_status);

    httpd_uri_t ota_upload = {
        .uri = "/ota/upload",
        .method = HTTP_POST,
        .handler = ota_upload_post_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &ota_upload);

    return ESP_OK;
}

static esp_err_t webrtc_http_server_init(esp_peer_signaling_cfg_t *cfg, esp_peer_signaling_handle_t *h)
{
    // Create signaling queue
    signaling_queue = xQueueCreate(MAX_SIGNALING_QUEUE_SIZE, sizeof(char *));
    if (!signaling_queue) {
        ESP_LOGE(TAG, "Failed to create signaling queue");
        return ESP_FAIL;
    }

    // Initialize HTTP server
    esp_err_t ret = init_http_server();
    if (ret != ESP_OK) {
        vQueueDelete(signaling_queue);
        signaling_queue = NULL;
        return ret;
    }
    sig_cfg = *cfg;
    esp_peer_signaling_ice_info_t ice_info = {
        .is_initiator = true,
        .server_info.stun_url = NULL,
    };
    // Notify for rule
    sig_cfg.on_ice_info(&ice_info, cfg->ctx);
    sig_cfg.on_connected(cfg->ctx);
    *h = (esp_peer_signaling_handle_t)signaling_queue;
    ESP_LOGI(TAG, "Success to init http server");
    return ESP_OK;
}

static int webrtc_http_server_send_msg(esp_peer_signaling_handle_t sig, esp_peer_signaling_msg_t *msg);

static int resend_all_candidate(esp_peer_signaling_handle_t sig, char *str)
{
    char *sdp_str = strdup(str);
    if (sdp_str) {
        char *line = strtok(sdp_str, "\r\n");
        while (line != NULL) {
            if (strncmp(line, "a=candidate:", 11) == 0) {
                // Create candidate message
                char *cand = line + 2;
                esp_peer_signaling_msg_t candidate_msg = { 0 };
                candidate_msg.type = ESP_PEER_SIGNALING_MSG_CANDIDATE;
                candidate_msg.data = (uint8_t *)cand;
                candidate_msg.size = strlen(cand);
                // Send candidate to peer
                webrtc_http_server_send_msg(sig, &candidate_msg);
            }
            line = strtok(NULL, "\r\n");
        }
        free(sdp_str);
    }
    return 0;
}

static int webrtc_http_server_send_msg(esp_peer_signaling_handle_t sig, esp_peer_signaling_msg_t *msg)
{
    if (signaling_queue == NULL || sig != signaling_queue || msg == NULL) {
        return -1;
    }
    cJSON *msg_root = cJSON_CreateObject();
    if (msg_root == NULL) {
        return -1;
    }
    switch (msg->type) {
        case ESP_PEER_SIGNALING_MSG_SDP:
            cJSON_AddStringToObject(msg_root, "type", "offer");
            cJSON_AddStringToObject(msg_root, "sdp", (char *)msg->data);
            break;
        case ESP_PEER_SIGNALING_MSG_CANDIDATE:
            cJSON_AddStringToObject(msg_root, "type", "candidate");
            cJSON_AddStringToObject(msg_root, "candidate", (char *)msg->data);
            break;
        case ESP_PEER_SIGNALING_MSG_BYE:
            cJSON_AddStringToObject(msg_root, "type", "bye");
            break;
        case ESP_PEER_SIGNALING_MSG_CUSTOMIZED:
            cJSON_AddStringToObject(msg_root, "type", "customized");
            cJSON_AddStringToObject(msg_root, "data", (char *)msg->data);
            break;
        default:
            cJSON_Delete(msg_root);
            // Not supported message
            return 0;
    }

    char *json_str = cJSON_PrintUnformatted(msg_root);
    cJSON_Delete(msg_root);
    if (json_str) {
        // When send into queue it will be released when received
        if (xQueueSend(signaling_queue, &json_str, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "Failed to send message to signaling queue");
            free(json_str);
        }
    }
    if (msg->type == ESP_PEER_SIGNALING_MSG_SDP) {
        resend_all_candidate(sig, (char *)msg->data);
    }
    return 0;
}

// Cleanup function
static int webrtc_http_server_deinit(esp_peer_signaling_handle_t sig)
{
    if (signaling_queue == NULL || sig != signaling_queue) {
        return -1;
    }
    ESP_LOGI(TAG, "Start to stop https server");
    if (signaling_queue) {
        // Clear and delete the queue
        char *msg = NULL;
        while (xQueueReceive(signaling_queue, &msg, 0) == pdTRUE) {
            if (msg) {
                free(msg);
            }
        }
    }
    if (event_stream_connected) {
        event_stream_stopping = true;
        ESP_LOGI(TAG, "Wait event stream stopped");
        // Wait for event stream to disconnected
        while (event_stream_connected) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    if (server) {
        httpd_ssl_stop(server);
        server = NULL;
    }
    if (signaling_queue) {
        vQueueDelete(signaling_queue);
        signaling_queue = NULL;
    }
    ESP_LOGI(TAG, "End to stop https server");
    return 0;
}

const esp_peer_signaling_impl_t *esp_signaling_get_http_impl(void)
{
    static const esp_peer_signaling_impl_t impl = {
        .start = webrtc_http_server_init,
        .send_msg = webrtc_http_server_send_msg,
        .stop = webrtc_http_server_deinit,
    };
    return &impl;
}
