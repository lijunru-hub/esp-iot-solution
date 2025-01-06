/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "app_uvc.h"

#define TAG "HTTP_SERVER"

#define STATIC_PATH "./spifss"

typedef struct {
    char id[8];
    uvc_dev_info_t info;
} camera_t;

typedef struct {
    camera_t cameras[MAX_CAMERAS];
    int camera_count;
    int active_camera_count;
} camera_system_t;

static camera_system_t camera_system = {0};

// 初始化摄像头数据
static void update_camera_system(void)
{
    int connected_num = 0;
    app_uvc_get_connect_dev_num(&connected_num);
    camera_system.camera_count = connected_num;
    camera_system.active_camera_count = 0;
    for (int i = 0; i < connected_num; ++i) {
        app_uvc_get_dev_frame_info(i, &camera_system.cameras[i].info);
        snprintf(camera_system.cameras[i].id, sizeof(camera_system.cameras[i].id), "%d", i);
        if (camera_system.cameras[i].info.if_streaming) {
            camera_system.active_camera_count++;
        }
    }
}

static esp_err_t static_file_handler(httpd_req_t *req)
{
    const char *uri = req->uri;
    char filepath[256];

    if (strcmp(uri, "/") == 0) {
        snprintf(filepath, sizeof(filepath), "%s/index.html", STATIC_PATH);
    } else {
        snprintf(filepath, sizeof(filepath), "%s%s", STATIC_PATH, uri);
    }

    FILE *file = fopen(filepath, "r");
    if (!file) {
        ESP_LOGE(TAG, "File not found: %s", filepath);
        snprintf(filepath, sizeof(filepath), "%s/index.html", STATIC_PATH);
        file = fopen(filepath, "r");
        if (!file) {
            ESP_LOGE(TAG, "Index file also not found.");
            httpd_resp_send_404(req);
            return ESP_FAIL;
        }
    }

    char buffer[1024];
    size_t read_bytes;
    while ((read_bytes = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        httpd_resp_send_chunk(req, buffer, read_bytes);
    }
    fclose(file);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

// API: GET /api/cameras
static esp_err_t get_cameras_handler(httpd_req_t *req)
{
    update_camera_system();
    char response[1024];
    int len = snprintf(response, sizeof(response),
                       "{\"limit\":%d,\"cameras\":[", MAX_CAMERAS);

    for (int i = 0; i < camera_system.camera_count; ++i) {
        camera_t *cam = &camera_system.cameras[i];
        len += snprintf(response + len, sizeof(response) - len,
                        "{\"id\":\"%s\",\"resolutions\":[",
                        cam->id);
        for (int j = 0; j < cam->info.resolution_count; ++j) {
            len += snprintf(response + len, sizeof(response) - len,
                            "{\"width\":%d,\"height\":%d,\"index\":%d}%s",
                            cam->info.resolution[j].width, cam->info.resolution[j].height, j,
                            (j < cam->info.resolution_count - 1) ? "," : "");
        }
        len += snprintf(response + len, sizeof(response) - len, "]}%s",
                        (i < camera_system.camera_count - 1) ? "," : "");
    }
    len += snprintf(response + len, sizeof(response) - len,
                    "],\"activated\":[");

    for (int i = 0; i < camera_system.camera_count; ++i) {
        if (camera_system.cameras[i].info.if_streaming) {
            camera_t *cam = &camera_system.cameras[i];

            len += snprintf(response + len, sizeof(response) - len,
                            "{\"id\":\"%s\",\"resolution\":{\"width\":%d,\"height\":%d, \"index\":%d},\"src\":\"%s\"}%s",
                            cam->id,
                            cam->info.resolution[cam->info.active_resolution].width,
                            cam->info.resolution[cam->info.active_resolution].height,
                            cam->info.active_resolution,
                            camera_system.activated[i].height,
                            camera_system.activated[i].src,
                            (i < camera_system.active_camera_count - 1) ? "," : "");
        }
    }
    len += snprintf(response + len, sizeof(response) - len, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, response, strlen(response));
    return ESP_OK;
}

// API: POST /api/active
static esp_err_t post_active_handler(httpd_req_t *req)
{
    char content[128];
    int ret = httpd_req_recv(req, content, sizeof(content));
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read request body");
        return ESP_FAIL;
    }

    char id[8];
    int width = 0, height = 0, resolution_index = 0;
    sscanf(content, "{\"id\":\"%7s\",\"resolution\":{\"width\":%d,\"height\":%d,\"index\":%d}}", id, &width, &height, &resolution_index);

    int index = atoi(id);
    if (index < 0 || index >= camera_system.camera_count) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid camera ID");
        return ESP_FAIL;
    }

    app_uvc_control_dev_by_index(index, true, resolution_index);
    camera_system.active_camera_count++;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"code\":200}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// API: POST /api/stop
static esp_err_t post_stop_handler(httpd_req_t *req)
{
    char content[128];
    int ret = httpd_req_recv(req, content, sizeof(content));
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read request body");
        return ESP_FAIL;
    }

    char id[8];
    sscanf(content, "{\"id\":\"%7s\"}", id);

    int index = atoi(id);
    if (index < 0 || index >= camera_system.camera_count) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Invalid camera ID");
        return ESP_FAIL;
    }

    app_uvc_control_dev_by_index(index, false, -1);
    camera_system.active_camera_count++;

    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"code\":200}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

// 注册路由
static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;

    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t cameras_get = {
            .uri = "/api/cameras",
            .method = HTTP_GET,
            .handler = get_cameras_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &cameras_get);

        httpd_uri_t active_post = {
            .uri = "/api/active",
            .method = HTTP_POST,
            .handler = post_active_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &active_post);

        httpd_uri_t stop_post = {
            .uri = "/api/stop",
            .method = HTTP_POST,
            .handler = post_stop_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &stop_post);

        httpd_uri_t stop_post = {
            .uri = "/api/stream/*",
            .method = HTTP_GET,
            .handler = get_stream_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &stop_post);

        httpd_uri_t static_handler = {
            .uri = "*",
            .method = HTTP_GET,
            .handler = static_file_handler,
            .user_ctx = NULL
        };
        httpd_register_uri_handler(server, &static_handler);

        return server;
    }

    return NULL;
}

void app_main()
{
    update_camera_system();
    start_webserver();
}
