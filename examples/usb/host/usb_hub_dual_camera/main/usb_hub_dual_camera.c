/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include "esp_log.h"
#include "app_https.h"
#include "app_wifi.h"
#include "app_uvc.h"

void app_main(void)
{
    // app_wifi_init();
    // app_https_init();
    app_uvc_init();

    vTaskDelay(5000 / portTICK_PERIOD_MS);

    int state = 0;
    int index = 0;
    while (1) {
        switch (state) {
        case 0:
            int num = 0;
            app_uvc_get_connect_dev_num(&num);
            if (num) {
                index = 0;
                state = 1;
            }
            break;

        case 1:
            app_uvc_control_dev_by_index(index, true, 0);
            state = 2;
            break;

        case 2:
            uvc_host_frame_t *frame = app_uvc_get_frame_by_index(index);
            // vTaskDelay(100 / portTICK_PERIOD_MS);
            if (frame) {
                app_uvc_return_frame_by_index(index, frame);
            } else {
                printf("frame null\n");
            }
            break;
        default:
            break;
        }
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
}
