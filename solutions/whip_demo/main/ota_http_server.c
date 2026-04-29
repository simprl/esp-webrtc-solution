#include <stdbool.h>
#include <stdlib.h>
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "ota_http_server.h"

#define OTA_HTTP_PORT       8080
#define OTA_UPLOAD_BUF_SIZE 4096

static const char *TAG = "OTA_HTTP";
static httpd_handle_t s_server = NULL;

static const char s_ota_page_html[] =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<title>ESP32-P4 OTA</title>"
    "<style>body{font:16px sans-serif;max-width:760px;margin:40px auto;padding:0 16px}"
    "button,input{font:inherit;margin:8px 0}pre{background:#111;color:#ddd;padding:12px;white-space:pre-wrap}"
    "</style></head><body><h1>ESP32-P4 OTA</h1>"
    "<p>Upload a firmware <code>.bin</code> built for this OTA partition layout.</p>"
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
    httpd_resp_send(req, s_ota_page_html, HTTPD_RESP_USE_STRLEN);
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
    cJSON_AddNumberToObject(root, "ota_http_port", OTA_HTTP_PORT);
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
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (update_partition == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }

    esp_err_t ret = esp_ota_begin(update_partition, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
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

int ota_http_server_start(void)
{
    if (s_server) {
        return 0;
    }

    httpd_config_t conf = HTTPD_DEFAULT_CONFIG();
    conf.server_port = OTA_HTTP_PORT;
    conf.stack_size = 8192;
    conf.max_uri_handlers = 8;
    conf.lru_purge_enable = true;
    conf.recv_wait_timeout = 10;
    conf.send_wait_timeout = 10;

    esp_err_t ret = httpd_start(&s_server, &conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    httpd_uri_t ota_page = {
        .uri = "/ota",
        .method = HTTP_GET,
        .handler = ota_page_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(s_server, &ota_page);

    httpd_uri_t ota_status = {
        .uri = "/ota/status",
        .method = HTTP_GET,
        .handler = ota_status_get_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(s_server, &ota_status);

    httpd_uri_t ota_upload = {
        .uri = "/ota/upload",
        .method = HTTP_POST,
        .handler = ota_upload_post_handler,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(s_server, &ota_upload);

    ESP_LOGI(TAG, "OTA HTTP server listening on :%d", OTA_HTTP_PORT);
    return ESP_OK;
}
