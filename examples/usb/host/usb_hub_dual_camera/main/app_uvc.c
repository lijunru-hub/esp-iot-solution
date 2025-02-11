/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "usb/uvc_host.h"
#include "app_uvc.h"

#define UVC_CAM_NUM             MAX_CAMERAS

#if CONFIG_SPIRAM
#define NUMBER_OF_FRAME_BUFFERS 6 // Number of frames from the camera
#else
#define NUMBER_OF_FRAME_BUFFERS 3 // Number of frames from the camera
#endif

#define UVC_DESC_DWFRAMEINTERVAL_TO_FPS(dwFrameInterval) (((dwFrameInterval) != 0) ? 10000000 / ((float)(dwFrameInterval)) : 0)

static const char *TAG = "uvc";

static const char *FORMAT_STR[] = {
    "FORMAT_UNDEFINED",
    "FORMAT_MJPEG",
    "FORMAT_YUY2",
    "FORMAT_H264",
    "FORMAT_H265",
};

typedef struct {
    uint8_t index;
    uint16_t dev_addr;
    uint8_t uvc_stream_index;
    uint16_t vid;
    uint16_t pid;
    uvc_host_stream_hdl_t stream;
    SemaphoreHandle_t device_disconnected_sem;
    QueueHandle_t frame_queue;
    bool if_streaming;
    int active_frame_index;                        // Only used for if_streaming is true
    size_t frame_info_num;
    TaskHandle_t task_hdl;
    uvc_host_frame_info_t frame_info[];
} uvc_dev_t;

static uvc_dev_t *uvc_dev[UVC_CAM_NUM];
static int uvc_dev_num = 0;

static void uvc_open_task(void *arg);

static void usb_lib_task(void *arg)
{
    // Install USB Host driver. Should only be called once in entire application
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskNotifyGive(arg);

    bool has_clients = true;
    bool has_devices = false;
    while (has_clients) {
        uint32_t event_flags;
        ESP_ERROR_CHECK(usb_host_lib_handle_events(portMAX_DELAY, &event_flags));
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            ESP_LOGI(TAG, "Get FLAGS_NO_CLIENTS");
            if (ESP_OK == usb_host_device_free_all()) {
                ESP_LOGI(TAG, "All devices marked as free, no need to wait FLAGS_ALL_FREE event");
                has_clients = false;
            } else {
                ESP_LOGI(TAG, "Wait for the FLAGS_ALL_FREE");
                has_devices = true;
            }
        }
        if (has_devices && event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGI(TAG, "Get FLAGS_ALL_FREE");
            has_clients = false;
        }
    }
    ESP_LOGI(TAG, "No more clients and devices, uninstall USB Host library");

    // Clean up USB Host
    vTaskDelay(100); // Short delay to allow clients clean-up
    usb_host_uninstall();
    ESP_LOGD(TAG, "USB Host library is uninstalled");
    vTaskDelete(NULL);
}

void driver_event_cb(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    switch (event->type) {
    case UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED: {
        ESP_LOGI(TAG, "Device connected");
        uvc_dev_num++;

        uvc_dev_t *dev = NULL;
        int i;
        for (i = 0; i < UVC_CAM_NUM; i++) {
            if (uvc_dev[i] == NULL) {
                uvc_dev[i] = (uvc_dev_t *)calloc(1, sizeof(uvc_dev_t) + (event->device_connected.frame_info_num) * sizeof(uvc_host_frame_info_t));
                assert(uvc_dev[i] != NULL);
                dev = uvc_dev[i];
                break;
            }
        }
        if (!dev) {
            ESP_LOGW(TAG, "Opened too many devices");
            break;
        }

        dev->index = i;
        dev->dev_addr = event->device_connected.dev_addr;
        dev->uvc_stream_index = event->device_connected.uvc_stream_index;
        dev->frame_info_num = event->device_connected.frame_info_num;
        ESP_LOGI(TAG, "Cam[%d] uvc_stream_index = %d", dev->index, dev->uvc_stream_index);

        uvc_host_frame_info_t *frame_info = (uvc_host_frame_info_t *)calloc(dev->frame_info_num, sizeof(uvc_host_frame_info_t));
        assert(frame_info);

        uvc_host_get_frame_list(dev->dev_addr, dev->uvc_stream_index, (uvc_host_frame_info_t (*)[])frame_info, &dev->frame_info_num);
        int pick_frame_info_num = 0;
        for (int i = 0; i < dev->frame_info_num; i++) {
            if (frame_info[i].format == UVC_VS_FORMAT_MJPEG) {
                dev->frame_info[pick_frame_info_num] = frame_info[i];
                pick_frame_info_num++;
                ESP_LOGI(TAG, "Pick Cam[%d] %s %d*%d@%.1ffps", dev->index, FORMAT_STR[frame_info[i].format], frame_info[i].h_res, frame_info[i].v_res, UVC_DESC_DWFRAMEINTERVAL_TO_FPS(frame_info[i].default_interval));
            } else {
                ESP_LOGI(TAG, "Drop Cam[%d] %s %d*%d@%.1ffps", dev->index, FORMAT_STR[frame_info[i].format], frame_info[i].h_res, frame_info[i].v_res, UVC_DESC_DWFRAMEINTERVAL_TO_FPS(frame_info[i].default_interval));
            }
        }
        dev->frame_info_num = pick_frame_info_num;

        if (pick_frame_info_num == 0) {
            ESP_LOGE(TAG, "Not supported FORMAT_MJPEG, destroy cam[%d]", dev->index);
            free(dev);
            dev = NULL;
            break;
        }
        free(frame_info);
        break;
    }
    }
}

void stream_callback(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    uvc_dev_t *dev = (uvc_dev_t *)user_ctx;
    switch (event->type) {
    case UVC_HOST_TRANSFER_ERROR:
        ESP_LOGE(TAG, "Cam[%d] USB error", dev->index);
        break;
    case UVC_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "Cam[%d] disconnected", dev->index);
        uvc_dev_num--;
        ESP_ERROR_CHECK(uvc_host_stream_close(event->device_disconnected.stream_hdl));
        xSemaphoreGive(dev->device_disconnected_sem);
        break;
    case UVC_HOST_FRAME_BUFFER_OVERFLOW:
        ESP_LOGW(TAG, "Cam[%d] Frame buffer overflow", dev->index);
        break;
    case UVC_HOST_FRAME_BUFFER_UNDERFLOW:
        ESP_LOGW(TAG, "Cam[%d] Frame buffer underflow", dev->index);
        break;
    default:
        abort();
        break;
    }
}

bool frame_callback(const uvc_host_frame_t *frame, void *user_ctx)
{
    uvc_dev_t *dev = (uvc_dev_t *)user_ctx;
    bool frame_processed = false; // If we return false from this callback, we must return the frame with uvc_host_frame_return(stream, frame);

    switch (frame->vs_format.format) {
    case UVC_VS_FORMAT_YUY2:
    case UVC_VS_FORMAT_H264:
    case UVC_VS_FORMAT_H265:
    case UVC_VS_FORMAT_MJPEG:
        // ESP_LOGI(TAG, "Cam[%d] Frame received, size: %d", dev->index, frame->data_len);
        break;
    default:
        ESP_LOGI(TAG, "Unsupported format!");
        break;
    }
    xQueueSendFromISR(dev->frame_queue, &frame, NULL);

    return frame_processed;
}

static esp_err_t uvc_open(uvc_dev_t *dev, int frame_index)
{
    const uvc_host_stream_config_t stream_config = {
        .event_cb = stream_callback,
        .frame_cb = frame_callback,
        .user_ctx = dev,
        .usb = {
            .dev_addr = dev->dev_addr,
            .vid = 0,
            .pid = 0,
            .uvc_stream_index = dev->uvc_stream_index,
        },
        .vs_format = {
            .h_res = dev->frame_info[frame_index].h_res,
            .v_res = dev->frame_info[frame_index].v_res,
            .fps = UVC_DESC_DWFRAMEINTERVAL_TO_FPS(dev->frame_info[frame_index].default_interval),
            .format = dev->frame_info[frame_index].format,
        },
        .advanced = {
            .number_of_frame_buffers = NUMBER_OF_FRAME_BUFFERS,
            /*!< TODO: resize this */
            .frame_size = 40 * 1024,
#if CONFIG_SPIRAM
            .frame_heap_caps = MALLOC_CAP_SPIRAM,
#else
            .frame_heap_caps = 0,
#endif
            .number_of_urbs = 3,
            .urb_size = 4 * 1024,
        },
    };

    ESP_LOGI(TAG, "Opening the UVC[%d]...", dev->index);
    esp_err_t err = uvc_host_stream_open(&stream_config, pdMS_TO_TICKS(5000), &dev->stream);
    if (ESP_OK != err) {
        ESP_LOGI(TAG, "Failed to open UVC[%d]", dev->index);
        return ESP_FAIL;
    }
    dev->active_frame_index = frame_index;
    return ESP_OK;
}

static bool uvc_open_start(uvc_dev_t *dev, int frame_index)
{
    ESP_ERROR_CHECK(uvc_open(dev, frame_index));
    ESP_ERROR_CHECK(uvc_host_stream_start(dev->stream));
    dev->if_streaming = true;
    return true;
}

static bool uvc_stop_close(uvc_dev_t *dev)
{
    ESP_ERROR_CHECK(uvc_host_stream_stop(dev->stream));
    // Clean up
    uvc_host_stream_close(dev->stream);
    dev->if_streaming = false;
    dev->active_frame_index = -1;
    return true;
}

static void uvc_open_task(void *arg)
{
    uvc_dev_t *dev = (uvc_dev_t *)arg;
    dev->device_disconnected_sem = xSemaphoreCreateBinary();
    assert(dev->device_disconnected_sem);
    dev->frame_queue = xQueueCreate(NUMBER_OF_FRAME_BUFFERS, sizeof(uvc_host_frame_t *));

    xSemaphoreTake(dev->device_disconnected_sem, portMAX_DELAY);
    // Clean up
    uvc_host_stream_close(dev->stream);
    int index = dev->index;
    vQueueDelete(dev->frame_queue);
    free(dev);
    uvc_dev[index] = NULL;
    vTaskDelete(NULL);
}

esp_err_t app_uvc_init(void)
{
    BaseType_t task_created = xTaskCreate(usb_lib_task, "usb_lib", 4096, xTaskGetCurrentTaskHandle(), 5, NULL);
    assert(task_created == pdPASS);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // UVC driver install
    const uvc_host_driver_config_t default_driver_config = {
        .driver_task_stack_size = 5 * 1024,
        .driver_task_priority = 5,
        .xCoreID = tskNO_AFFINITY,
        .create_background_task = true,
        .event_cb = driver_event_cb,
    };
    ESP_ERROR_CHECK(uvc_host_install(&default_driver_config));
    return ESP_OK;
}

esp_err_t app_uvc_control_dev_by_index(int index, bool if_open, int resolution_index)
{
    ESP_RETURN_ON_FALSE(index < UVC_CAM_NUM, ESP_ERR_INVALID_ARG, TAG, "Invalid index");
    ESP_RETURN_ON_FALSE(uvc_dev[index] != NULL, ESP_ERR_INVALID_STATE, TAG, "UVC[%d] is not initialized", index);

    if (uvc_dev[index]->if_streaming == if_open) {
        return ESP_OK;
    }

    if (if_open) {
        if (!uvc_dev[index]->task_hdl) {
            BaseType_t task_created = xTaskCreate(uvc_open_task, "uvc_open_task", 4096, (void *)uvc_dev[index], 5, &uvc_dev[index]->task_hdl);
            assert(task_created == pdPASS);
        }

        uvc_open_start(uvc_dev[index], resolution_index);
    } else {
        uvc_host_frame_t *frame = NULL;
        while (xQueueReceive(uvc_dev[index]->frame_queue, &frame, 0) == pdTRUE) {
            uvc_host_frame_return(uvc_dev[index]->);
            app_uvc_return_frame_by_index(uvc_dev[index]->stream, frame);
        }
        uvc_stop_close(uvc_dev[index]);
    }
    return ESP_OK;
}

esp_err_t app_uvc_get_dev_frame_info(int index, uvc_dev_info_t *dev_info)
{
    ESP_RETURN_ON_FALSE(index < UVC_CAM_NUM, ESP_ERR_INVALID_ARG, TAG, "Invalid index");
    ESP_RETURN_ON_FALSE(dev_info != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid pointer");
    ESP_RETURN_ON_FALSE(uvc_dev[index] != NULL, ESP_ERR_INVALID_STATE, TAG, "UVC[%d] is not initialized", index);

    dev_info->index  = uvc_dev[index]->index;
    dev_info->if_streaming = uvc_dev[index]->if_streaming;
    dev_info->resolution_count = uvc_dev[index]->frame_info_num;
    dev_info->active_resolution = uvc_dev[index]->active_frame_index;
    assert(dev_info->resolution_count <= MAX_RESOLUTION);

    for (int i = 0; i < uvc_dev[index]->frame_info_num; i++) {
        dev_info->resolution[i].width = uvc_dev[index]->frame_info[i].h_res;
        dev_info->resolution[i].height = uvc_dev[index]->frame_info[i].v_res;
    }

    return ESP_OK;
}

esp_err_t app_uvc_get_connect_dev_num(int *num)
{
    ESP_RETURN_ON_FALSE(num != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid pointer");
    *num = uvc_dev_num;
    return ESP_OK;
}

uvc_host_frame_t *app_uvc_get_frame_by_index(int index)
{
    ESP_RETURN_ON_FALSE(index < UVC_CAM_NUM, NULL, TAG, "Invalid index");
    ESP_RETURN_ON_FALSE(uvc_dev[index] != NULL, NULL, TAG, "UVC[%d] is not initialized", index);

    uvc_host_frame_t *frame = NULL;

    if (xQueueReceive(uvc_dev[index]->frame_queue, &frame, pdMS_TO_TICKS(100)) == pdTRUE) {
        return frame;
    } else {
        return NULL;
    }
}

esp_err_t app_uvc_return_frame_by_index(int index, uvc_host_frame_t *frame)
{
    ESP_RETURN_ON_FALSE(index < UVC_CAM_NUM, ESP_ERR_INVALID_ARG, TAG, "Invalid index");
    ESP_RETURN_ON_FALSE(uvc_dev[index] != NULL, ESP_ERR_INVALID_STATE, TAG, "UVC[%d] is not initialized", index);

    if (frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return uvc_host_frame_return(uvc_dev[index]->stream, frame);
}
