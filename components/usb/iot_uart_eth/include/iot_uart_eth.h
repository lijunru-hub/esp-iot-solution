/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_err.h"
#include "iot_eth_interface.h"
#include "driver/uart.h"
#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief
 */
typedef struct {
    uart_port_t uart_num;
    int baud_rate;
    int tx_io_num;
    int rx_io_num;
    int rx_buffer_size;
    int intr_alloc_flags;
    int mrdy_io_num;
    int srdy_io_num;
} iot_uart_eth_config_t;

typedef void (*atUrcCb_Func)(void *);
#define AT_CALLBACK_CNT         (3)

typedef struct {
    iot_eth_driver_t base;
    iot_eth_mediator_t *mediator;
    iot_uart_eth_config_t config;
    QueueHandle_t uart_event_queue;
    QueueHandle_t uart_tx_queue;
    EventGroupHandle_t event_group;
    QueueHandle_t at_rx_queue;
    QueueHandle_t at_task_queue;
    SemaphoreHandle_t srdy_sem;
    uint8_t at_state;                   // AT state machine
    bool network_status;                // Network status
    bool connect_status;
    bool pin_ready;
    bool hand_shake_status;
    bool uart_rx_flag;
    bool stop_flag;
    bool modem_sleep_flag;
    bool mrdy_busy;
    char imei[16];
    char iccid[24];
    uint8_t mac_addr[6];
    uint8_t eth_mac_addr[6];
    uint32_t seq_no;
    char *modem_revision;
    char *urc_buf;
    uint8_t at_urc_cb_cnt;
    atUrcCb_Func at_urc_cb_fn[AT_CALLBACK_CNT+1];
} uart_eth_t;


esp_err_t iot_eth_new_uart_eth(const iot_uart_eth_config_t *config, iot_eth_driver_t **ret_handle);
esp_err_t uart_eth_send_at(iot_eth_driver_t *driver, const char *at_cmd, char *resp, size_t resp_len,uint32_t timeout_ms);
void register_uart_eth_at_urc_callback(iot_eth_driver_t *driver,atUrcCb_Func urcFn);


#ifdef __cplusplus
}
#endif
