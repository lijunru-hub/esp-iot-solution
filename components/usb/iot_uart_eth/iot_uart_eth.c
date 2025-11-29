/*
 * SPDX-FileCopyrightText: 2024-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "esp_mac.h"
#include "esp_event.h"
#include "iot_eth_types.h"
#include "iot_uart_eth_at.h"
#include "iot_uart_eth.h"
#include "driver/uart.h"
#include "driver/gpio.h"

static const char *TAG = "uart_4g";

#define UART_ETH_DEBUG_LOG_ENABLE 0

#define UART_ETH_START (1 << 0)
#define UART_ETH_CONNECTED (1 << 1)
#define UART_ETH_DISCONNECTED (1 << 2)  // Not support yet
#define UART_ETH_LINE_CHANGE (1 << 3)   // Not support yet
#define UART_ETH_STOP (1 << 4)

#define UART_ETH_TASK_STOP_DONE (1 << 5)
#define UART_ETH_RX_TASK_STOP_DONE (1 << 6)
#define UART_ETH_TX_TASK_STOP_DONE (1 << 7)
#define UART_ETH_AT_TASK_STOP_DONE (1 << 8)

#define UART_ETH_EVENT_ALL (UART_ETH_START | UART_ETH_CONNECTED | UART_ETH_DISCONNECTED | UART_ETH_LINE_CHANGE | UART_ETH_STOP)

#define UART_ETH_STOP_EVENT_ALL (UART_ETH_TASK_STOP_DONE | UART_ETH_RX_TASK_STOP_DONE | UART_ETH_TX_TASK_STOP_DONE | UART_ETH_AT_TASK_STOP_DONE)

#define ENTER_LOW_POWER_TIMEOUT_S (5) // 5 seconds

typedef enum {
    UART_ETH_FLOW_CONTROL_XON,        /**< permit to send */
    UART_ETH_FLOW_CONTROL_XOFF        /**< shall not send */
} uart_eth_flow_control_t;

typedef enum {
    UART_ETH_PKG_TYPE_ETH,
    UART_ETH_PKG_TYPE_AT,
} uart_eth_pkg_type_t;

typedef union {
    uint8_t bytes[4];
    struct {
        uint32_t payload_length: 12;
        uint32_t seq_no:          4;
        uint32_t flow_control:    1;
        uint32_t bContinue:       1;
        uint32_t type:            2;
        uint32_t resv:            4;
        uint32_t check_sum:       8;  // XOR of Frame head byte0-2
    } field;
} __attribute__((packed)) uart_eth_frame_header_t;

typedef struct {

    uint8_t *data;
    size_t len;
} at_response_t;

typedef struct {
    uint8_t dir;
    void *data;
    size_t len;
} at_proc_t;

typedef struct {
    uint8_t *data;
    size_t len;
} uart_sent_t;

static void modemInitCfgCb(void *arg);
static esp_err_t atCmdInput(atCmd_t * at_in);

static const at_chat_t atInitChatList[] = {
    [AT_1] = {"AT\r", "OK", 20, 500, AT_ECRST},
    [AT_ECRST] = {"AT+ECRST\r", "OK", 1, 0, AT_2, AT_2},
    [AT_2] = {"AT\r", "OK", 20, 500, AT_ECNETCFG_Q},
    [AT_ECNETCFG_Q] = {"AT+ECNETCFG?\r", "+ECNETCFG: \"nat\",1", 1, 1000, AT_CGMR, AT_ECPCFG},
    [AT_ECPCFG] = {"AT+ECPCFG=\"usbCtrl\",1\r", "OK", 3, 1000, AT_CEREG_S, AT_CEREG_S},
    [AT_ECURC] = {"AT+ECURC=\"RING\",1;+ECURC=\"NO CARRIER\",1\r", "OK", 3, 300, AT_COLP},
    [AT_COLP] = {"AT+COLP=1\r", "OK", 3, 1000, AT_CEREG_S},
    [AT_CEREG_S] = {"AT+CEREG=1\r", "OK", 3, 1000, AT_ECNETCFG_S,AT_ECNETCFG_S},
    [AT_ECNETCFG_S] = {"AT+ECNETCFG=\"nat\",1,\"192.168.10.2\"\r", "OK", 3, 1000, AT_W,AT_W},
    [AT_W] = {"AT&W\r", "OK", 3, 300, AT_ECRST},
    [AT_CGMR] = {"AT+CGMR\r", "OK", 3, 300, AT_CGSN_S1,AT_CGSN_S1},
    [AT_CGSN_S1] = {"AT+CGSN=1\r", "OK", 3, 300, AT_CPIN_Q,AT_CPIN_Q},
    [AT_CPIN_Q] = {"AT+CPIN?\r", "+CPIN: READY", 8, 1000,AT_ECICCID},
    [AT_ECICCID] = {"AT+ECICCID\r", "OK", 3, 300, AT_CEREG_Q,AT_CEREG_Q},
    [AT_CEREG_Q] = {"AT+CEREG?\r", "+CEREG: 1,1", 120, 1000, AT_ECNETDEVCTL},
    [AT_ECNETDEVCTL] = {"AT+ECNETDEVCTL=2,1,1\r", "OK", 1, 0},
    [AT_CIREG_Q] = {"AT+CIREG?\r", "+CIREG: 2,1,5", 15, 1000},
};

static uint8_t check_sum(uart_eth_frame_header_t *header)
{
    uint32_t csum = header->bytes[0] + header->bytes[1] + header->bytes[2];
    return (uint8_t)((csum >> 8) ^ csum ^ 0x3);
}

static int read_srdy(uart_eth_t *uart_eth)
{
    return gpio_get_level(uart_eth->config.srdy_io_num);
}

static void set_mrdy(uart_eth_t *uart_eth, bool level)
{
    gpio_set_level(uart_eth->config.mrdy_io_num, level);
}


static void IRAM_ATTR uart_eth_srdy_isr_handler(void *arg)
{
    uart_eth_t *uart_eth = (uart_eth_t *)arg;
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    if(!uart_eth->mrdy_busy){
        set_mrdy(uart_eth, false);
    }
    xSemaphoreGiveFromISR(uart_eth->srdy_sem, &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken) {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t uart_eth_send_frame(uart_eth_t *uart_eth, uint8_t *buffer, size_t buflen, uart_eth_pkg_type_t type)
{
    esp_err_t ret = ESP_OK;
    uart_eth_frame_header_t *hdr;
    uart_sent_t frame;
    hdr = (uart_eth_frame_header_t *)calloc(1, sizeof(uart_eth_frame_header_t) + buflen);
    if (hdr == NULL) {
        return ESP_ERR_NO_MEM;
    }
    hdr->field.payload_length = buflen;
    hdr->field.flow_control = UART_ETH_FLOW_CONTROL_XON;
    hdr->field.type = type;
    hdr->field.seq_no = uart_eth->seq_no++;
    hdr->field.bContinue = false;
    hdr->field.check_sum = check_sum(hdr);
    memcpy((uint8_t *)hdr + sizeof(uart_eth_frame_header_t), buffer, buflen);
    frame.data = (uint8_t *)hdr;
    frame.len = sizeof(uart_eth_frame_header_t) + buflen;
    xQueueSend(uart_eth->uart_tx_queue, &frame, portMAX_DELAY);
    return ret;
}


static void uart_eth_at_resp_cb(void *arg)
{
    atCmd_t *at = (atCmd_t *)arg;
    if(at->resp_sem != NULL){
        xSemaphoreGive(at->resp_sem);
    }
}


esp_err_t uart_eth_send_at(iot_eth_driver_t *driver, const char *at_cmd, char *resp, size_t resp_len,uint32_t timeout_ms)
{
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    esp_err_t ret= ESP_OK;
    atCmd_t at_in = {0};
    at_in.cmd = (char *)at_cmd;
    at_in.response = resp;
    at_in.respLen = resp_len;
    at_in.timeout = timeout_ms;
    at_in.respCb = uart_eth_at_resp_cb;
    at_in.port = (void *)uart_eth;
    at_in.resp_sem = xSemaphoreCreateBinary();
    if(at_in.resp_sem == NULL) {
        ESP_LOGE(TAG,"uart_eth_send_at resp_sem malloc failed");
        return ESP_FAIL;
    }
    if(atCmdInput(&at_in) != ESP_OK){
        ESP_LOGE(TAG,"uart_eth_send_at input failed");
        vSemaphoreDelete(at_in.resp_sem);
        return ESP_FAIL;
    }
    if(xSemaphoreTake(at_in.resp_sem, pdMS_TO_TICKS(timeout_ms+50)) != pdTRUE) {
        ESP_LOGE(TAG,"uart_eth_send_at timeout");
        ret = ESP_ERR_TIMEOUT;
    }
    if(at_in.response != NULL && at_in.response[0] == '\0') {
        ESP_LOGE(TAG,"uart_eth_send_at timeout");
        ret = ESP_ERR_TIMEOUT;
    }
    vSemaphoreDelete(at_in.resp_sem);
    return ret;
}

/**
 * @brief Hand shake with 4G module, send command to 4G module
 *
 * @param uart_eth
 */
static esp_err_t uart_eth_hand_shake(uart_eth_t *uart_eth)
{
    uint8_t tx_req[12] = {0x53, 0x50, 0x49, 0x43, 0x02, 0x04, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00};

    return uart_eth_send_frame(uart_eth, tx_req, 12, UART_ETH_PKG_TYPE_ETH);
}

static esp_err_t uart_eth_ack_check(uint8_t *buf, size_t len)
{
    if (len < 6) {
        return ESP_FAIL;
    }
    uint8_t cmp[6] = {0x53, 0x50, 0x49, 0x43, 0x01, 0x80};
    for (int i = 0; i < 6; i++) {
        if (buf[i] != cmp[i]) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static esp_err_t uart_eth_handle_at_recv_data(uart_eth_t *uart_eth, uint8_t *buf, size_t len)
{
    esp_err_t ret = ESP_OK;
    at_response_t at_response;
    at_response.data = buf;
    at_response.len = len;
    at_proc_t at_send = {0};
    at_send.dir = AT_TASK_RX;
    at_send.data = (void *)buf;
    at_send.len = len;
    xQueueSend(uart_eth->at_rx_queue, &at_response, pdMS_TO_TICKS(0));
    if(xQueueSend(uart_eth->at_task_queue, &at_send, pdMS_TO_TICKS(1)) != pdTRUE){
        ESP_LOGW(TAG, "AT task queue full, drop received AT data");
        free(buf);
        ret = ESP_FAIL;
    }
    return ret;
}

static esp_err_t uart_eth_handle_recv_data(uart_eth_t *uart_eth)
{
    esp_err_t ret = ESP_OK;
    int rx_length = 0;
    uint8_t *buf = NULL;
    uint8_t au8hdr[sizeof(uart_eth_frame_header_t)];
    size_t available;

    uart_get_buffered_data_len(uart_eth->config.uart_num, &available);
    if (available < sizeof(uart_eth_frame_header_t)) {
        #if UART_ETH_DEBUG_LOG_ENABLE
        ESP_LOGW(TAG, "Failed to read header from UART");
        #endif
        uart_flush_input(uart_eth->config.uart_num);
        xQueueReset(uart_eth->uart_event_queue);
        ret = ESP_FAIL;
        goto exit;
    }

    uart_eth_frame_header_t *hdr=(uart_eth_frame_header_t *)au8hdr;
    rx_length = uart_read_bytes(uart_eth->config.uart_num, hdr, sizeof(uart_eth_frame_header_t), pdMS_TO_TICKS(0));
    // payload_length , seq_no, check_sum
   
    ESP_LOGD(TAG, "payload_length: %d, seq_no: %d, check_sum: 0x%x",hdr->field.payload_length, hdr->field.seq_no, hdr->field.check_sum);
    if (check_sum(hdr) != hdr->field.check_sum) {
        #if UART_ETH_DEBUG_LOG_ENABLE
        ESP_LOGW(TAG, "Invalid check sum");
        #endif
        vTaskDelay(pdMS_TO_TICKS(10));
        uart_flush_input(uart_eth->config.uart_num);
        if(uxQueueMessagesWaiting (uart_eth->uart_event_queue)){
            xQueueReset(uart_eth->uart_event_queue);
        }
        ret = ESP_FAIL;
        goto exit;
    }

    ESP_LOGD(TAG, "payload_length: %d", hdr->field.payload_length);

    buf = malloc(hdr->field.payload_length+1);
    if (buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for buffer");
        ret = ESP_ERR_NO_MEM;
        goto exit;
    }
    
    rx_length = uart_read_bytes(uart_eth->config.uart_num, buf, hdr->field.payload_length, pdMS_TO_TICKS(30));
    if (rx_length < hdr->field.payload_length) {
        ESP_LOGE(TAG, "Failed to read payload from UART");
        uart_flush_input(uart_eth->config.uart_num);
        xQueueReset(uart_eth->uart_event_queue);
        ret = ESP_FAIL;
        goto exit;
    }

    uart_get_buffered_data_len(uart_eth->config.uart_num, &available);
    if (available == 0 && uxQueueMessagesWaiting (uart_eth->uart_event_queue)) {
        xQueueReset(uart_eth->uart_event_queue);
    }
    if (hdr->field.type == UART_ETH_PKG_TYPE_ETH) {
        if (uart_eth->connect_status == false) {
            if (uart_eth_ack_check(buf, hdr->field.payload_length) == ESP_OK) {
                uart_eth->connect_status = true;
                ESP_LOGI(TAG, "Modem ACK check success");
                xEventGroupSetBits(uart_eth->event_group, UART_ETH_CONNECTED);
            }
            free(buf);
        } else {
            uart_eth->mediator->stack_input(uart_eth->mediator, buf, hdr->field.payload_length);
        }
    } else if (hdr->field.type == UART_ETH_PKG_TYPE_AT) {
        buf[hdr->field.payload_length] = '\0';
        uart_eth_handle_at_recv_data(uart_eth, buf, hdr->field.payload_length);
    }
    /*
     * Let slave send next frame
     *
     * ___|‾‾‾‾‾‾‾‾‾‾‾‾‾‾‾|___   MRDY
     *    ↑               ↑
     *    0us            50us
     */
    // taskENTER_CRITICAL(0);
    uart_eth->mrdy_busy=true;
    set_mrdy(uart_eth, true);
    esp_rom_delay_us(50);
    set_mrdy(uart_eth, false);
    uart_eth->mrdy_busy=false;
    // taskEXIT_CRITICAL(0);
    return ESP_OK;
exit:
    if (buf) {
        free(buf);
    }
    return ret;
}


static esp_err_t uart_eth_transmit(iot_eth_driver_t *h, uint8_t *buffer, size_t buflen)
{
    uart_eth_t *uart_eth = __containerof(h, uart_eth_t, base);

    if (uart_eth->connect_status == false) {
        return ESP_ERR_INVALID_STATE;
    }

    return uart_eth_send_frame(uart_eth, buffer, buflen, UART_ETH_PKG_TYPE_ETH);
}

static esp_err_t uart_eth_get_addr(iot_eth_driver_t *driver, uint8_t *mac_address)
{
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    ESP_RETURN_ON_FALSE(uart_eth->mac_addr != NULL, ESP_ERR_INVALID_STATE, TAG, "MAC address can not be NULL");
    memcpy(mac_address, uart_eth->mac_addr, 6);
    return ESP_OK;
}

static esp_err_t uart_eth_set_mediator(iot_eth_driver_t *driver, iot_eth_mediator_t *mediator)
{
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    uart_eth->mediator = mediator;
    return ESP_OK;
}

static void _uart_tx_task(void *arg)
{
    uart_eth_t *uart_eth = (uart_eth_t *)arg;
    uart_sent_t frame;
    BaseType_t type ;
    uint32_t loopcnt=0;
    set_mrdy(uart_eth, false);
    while (1)
    {
        if (uart_eth->stop_flag) {
            break;
        }
        if(uart_eth->uart_rx_flag){
            uart_eth->uart_rx_flag=false;
            uart_eth->modem_sleep_flag=false;
            loopcnt=0;
        }
        type = xQueueReceive(uart_eth->uart_tx_queue, &frame, pdMS_TO_TICKS(1000));
        if (type != pdPASS){
            loopcnt++;
            if(loopcnt>=ENTER_LOW_POWER_TIMEOUT_S){
                if(loopcnt==ENTER_LOW_POWER_TIMEOUT_S){
                    set_mrdy(uart_eth, true);
                }
                if(read_srdy(uart_eth)){
                    if(uart_eth->modem_sleep_flag==false){
                        vTaskDelay(pdMS_TO_TICKS(2));
                        if(read_srdy(uart_eth)){
                            uart_eth->modem_sleep_flag=true;
                            ESP_LOGI(TAG, "modem enter low power mode");
                        }
                    }
                }else{
                    uart_eth->modem_sleep_flag=false;
                }
                loopcnt=ENTER_LOW_POWER_TIMEOUT_S;
            }
        }
        if (type == pdPASS && frame.len) {
            loopcnt=0;
            xSemaphoreTake(uart_eth->srdy_sem, pdMS_TO_TICKS(0));
            // set MRDY to low, let slave to wake up
            if(!uart_eth->mrdy_busy){
                set_mrdy(uart_eth, false);
            }
            // wait the slave to be ready
            if (read_srdy(uart_eth)) {
                uart_eth->modem_sleep_flag=false;
                ESP_LOGI(TAG, "wait for the modem to wake up");
                if (pdPASS != xSemaphoreTake(uart_eth->srdy_sem, pdMS_TO_TICKS(50))) {
                    ESP_LOGE(TAG, "wait for the modem to wake up, timeout");
                }
                else{
                    ESP_LOGI(TAG, "modem wake up success");
                }
            }
            int tx_length = uart_write_bytes(uart_eth->config.uart_num, frame.data, frame.len);
            if (tx_length != frame.len) {
                ESP_LOGE(TAG, "Failed to write to UART");
            }
            uart_wait_tx_done(uart_eth->config.uart_num, pdMS_TO_TICKS(1000));
            /**
             * wait the slave handle the frame, max wait for 20ms
             *
             * ___|‾‾‾|___
             * ↑      ↑
             * 0us    50us
             *
             */
            if (pdPASS != xSemaphoreTake(uart_eth->srdy_sem, pdMS_TO_TICKS(20))) {
                #if UART_ETH_DEBUG_LOG_ENABLE
                ESP_LOGE(TAG, "wait for the slave to handle the frame timeout");
                #endif
            }
            free(frame.data);
        }
    }
    ESP_LOGI(TAG, "uart tx task exit");
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_TX_TASK_STOP_DONE);
    vTaskDelete(NULL);
}

static void _uart_rx_task(void *arg)
{
    uart_eth_t *uart_eth = (uart_eth_t *)arg;
    while (1) {
        if (uart_eth->stop_flag) {
            break;
        }
        uart_event_t event;
        if (xQueueReceive(uart_eth->uart_event_queue, &event, pdMS_TO_TICKS(1000)) == pdPASS) {
            if (event.type == UART_DATA) {
                // ESP_LOGW(TAG, "UART ETH data received, length: %d", event.size);
                uart_eth->uart_rx_flag=true;
                uart_eth_handle_recv_data(uart_eth);
            }
        }
    }
    ESP_LOGI(TAG, "uart rx task exit");
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_RX_TASK_STOP_DONE);
    vTaskDelete(NULL);
}

static void _uart_eth_task(void *arg)
{
    uart_eth_t *uart_eth = (uart_eth_t *)arg;
    while (1) {
        uint32_t events = xEventGroupWaitBits(uart_eth->event_group, UART_ETH_EVENT_ALL, pdTRUE, pdFALSE, pdMS_TO_TICKS(5000));
        if (events & UART_ETH_START) {
            ESP_LOGI(TAG, "UART ETH start");
            atCmd_t at_in = {0};
            uint16_t idx=AT_1;
            uart_eth->at_state = idx;
            at_in.cmd = atInitChatList[idx].cmd;
            at_in.expect=atInitChatList[idx].expect;
            at_in.repeat = atInitChatList[idx].repeat;
            at_in.interval = atInitChatList[idx].interval;
            at_in.timeout = 1000;
            at_in.respCb = modemInitCfgCb;
            at_in.port = (void *)uart_eth;
            atCmdInput(&at_in);
            while(uart_eth->connect_status == false){
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            uart_eth->mediator->on_stage_changed(uart_eth->mediator, IOT_ETH_STAGE_GET_MAC, NULL);
        }
        if (events & UART_ETH_CONNECTED) {
            ESP_LOGI(TAG, "UART ETH connected");
            iot_eth_link_t link = IOT_ETH_LINK_UP;
            uart_eth->mediator->on_stage_changed(uart_eth->mediator, IOT_ETH_STAGE_LINK, &link);
        }
        if (events & UART_ETH_STOP) {
            ESP_LOGI(TAG, "UART ETH stop");
            uart_eth->connect_status = false;
            uart_eth->stop_flag = true;
            // Not clear UART_ETH_STOP bits
            //xEventGroupSetBits(uart_eth->event_group, UART_ETH_STOP);
            break;
        }
    }
    ESP_LOGI(TAG, "UART ETH task exit");
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_TASK_STOP_DONE);
    vTaskDelete(NULL);
}

void register_uart_eth_at_urc_callback(iot_eth_driver_t *driver,atUrcCb_Func urcFn)
{
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    if (uart_eth->at_urc_cb_cnt >= (AT_CALLBACK_CNT)) {
         ESP_LOGE(TAG, "at urc callback full\n");
        return;
    }
    uart_eth->at_urc_cb_cnt++;
    uart_eth->at_urc_cb_fn[uart_eth->at_urc_cb_cnt] = urcFn;
}


static void register_uart_eth_at_urc_callback_internal(void *arg,atUrcCb_Func urcFn)
{
    uart_eth_t *uart_eth = __containerof(arg, uart_eth_t, base);
    uart_eth->at_urc_cb_fn[AT_CALLBACK_CNT] = urcFn;
}


static void modem_at_urc_callback(void *arg)
{
    uart_eth_t *uart_eth = __containerof(arg, uart_eth_t, base);
    if(strstr(uart_eth->urc_buf,"+ECNETDEVCTL: 0") != NULL)
    {
        uart_eth->network_status = false;
    }
    else if(strstr(uart_eth->urc_buf,"+ECNETDEVCTL: 1") != NULL)
    {
        uart_eth->network_status = true;
    }
}

static void modemInitCfgCb(void *arg)
{
    uint16_t idx,nextIdx;
    atCmd_t *at = (atCmd_t *)arg;
    uart_eth_t *uart_eth = (uart_eth_t *)at->port;
    idx = uart_eth->at_state;
    if (at->result == ESP_OK){
        nextIdx = atInitChatList[idx].match;
        switch (idx)
        {
        case AT_ECRST:
            vTaskDelay(pdMS_TO_TICKS(1500));
            break;
        case AT_CGMR:
            if(uart_eth->modem_revision == NULL){
                uart_eth->modem_revision = calloc(1, strlen(at->response));
                if(strstr((char *)at->response, "+CGMR:"))
                    sscanf((char *)at->response, "\r\n+CGMR: \r\n%[^\r\n]", uart_eth->modem_revision);
                else
                    sscanf((char *)at->response, "\r\n%[^\r\n]", uart_eth->modem_revision);
            }
            ESP_LOGD(TAG, "Modem Revision: %s", uart_eth->modem_revision);
            break;
        case AT_CGSN_S1:
            sscanf((char *)at->response, "\r\n+CGSN: \"%15s", uart_eth->imei);
            ESP_LOGD(TAG, "Modem IMEI: %s", uart_eth->imei);
            break;
        case AT_ECICCID:
            sscanf((char *)at->response, "\r\n+ECICCID: %20s", uart_eth->iccid);
            ESP_LOGD(TAG, "Modem ICCID: %s", uart_eth->iccid);
            ESP_LOGI(TAG, "Modem starting network search...");
            break;
        case AT_ECNETDEVCTL:
            uart_eth_hand_shake(uart_eth);
            break;
        case AT_ECPCFG:
            ESP_LOGI(TAG, "Modem first-time setup");
            break;
        
        }
    }
    else{
        if(at->free_cnt==0){
            nextIdx = atInitChatList[idx].mismatch;
        }
        else{
            nextIdx = 0;
        }
        if (at->result != ESP_ERR_TIMEOUT){
            switch (idx)
            {
            case AT_CPIN_Q:
                if(strstr((char *)at->response, "+CME ERROR: 10")){
                    uart_eth->pin_ready = false;
                    ESP_LOGW(TAG, "SIM card not ready");
                }
                break;
            }
        }

    }
    if(nextIdx){
        uart_eth->at_state = nextIdx;
        atCmd_t at_in = {0};
        at_in.cmd = atInitChatList[nextIdx].cmd;
        at_in.expect=atInitChatList[nextIdx].expect;
        at_in.repeat = atInitChatList[nextIdx].repeat;
        at_in.interval = atInitChatList[nextIdx].interval;
        at_in.timeout = 1000;
        at_in.respCb = modemInitCfgCb;
        at_in.port = (void *)uart_eth;
        atCmdInput(&at_in);
    }
}

static esp_err_t atCmdInput(atCmd_t * at_in)
{
    int cmdLen = strlen(at_in->cmd)+2;
    int expectLen = 0;
    if(at_in->expect != NULL) {
        expectLen = strlen(at_in->expect)+2;
    }
    atCmd_t *atCmdBuf  = calloc(1,sizeof(atCmd_t)+cmdLen+expectLen);
    if(atCmdBuf == NULL) {
        ESP_LOGE(TAG,"atCmdInput malloc failed");
        return ESP_FAIL;
    }
    memcpy(atCmdBuf,at_in,sizeof(atCmd_t));
    atCmdBuf->cmd = (char *)atCmdBuf+sizeof(atCmd_t);
    memcpy(atCmdBuf->cmd,at_in->cmd,cmdLen-2);
    if(atCmdBuf->cmd[0] == 'A' && atCmdBuf->cmd[1] == 'T') {
        if(!(atCmdBuf->cmd[cmdLen-3] == '\r' || atCmdBuf->cmd[cmdLen-4] == '\r'))
            atCmdBuf->cmd[cmdLen-2] = '\r';
    }
    if(expectLen>0){
        atCmdBuf->expect = atCmdBuf->cmd+cmdLen;
        memcpy(atCmdBuf->expect,at_in->expect,expectLen-2);
    }
    if(atCmdBuf->repeat<1) {
        atCmdBuf->repeat = 1;
    }
    if(atCmdBuf->interval < 100) {
        atCmdBuf->interval = 100;
    }
    atCmdBuf->free_cnt=atCmdBuf->repeat;
    atCmdBuf->repeat--;
    if(atCmdBuf->response != NULL && atCmdBuf->respLen > 0) {
        atCmdBuf->response[0] = '\0';
    }
    at_proc_t at_send = {0};
    uart_eth_t *uart_eth = (uart_eth_t *)atCmdBuf->port;
    at_send.dir = AT_TASK_TX;
    at_send.data = (void *)atCmdBuf;
    at_send.len = 0;
    if (xQueueSend(uart_eth->at_task_queue, &at_send, pdMS_TO_TICKS(1)) != pdTRUE) {
        ESP_LOGE(TAG,"atCmdInput xQueueSend failed");
        free(atCmdBuf);
        return ESP_FAIL;
    }
    return ESP_OK;
}


static void atCmdRepeatCb(TimerHandle_t xTimer)
{    
    atCmd_t *at = (atCmd_t *)pvTimerGetTimerID(xTimer);
    if (at->hAtTmr&&at->repeat>0) {
        at->repeat--;
        at_proc_t at_send = {0};
        uart_eth_t *uart_eth = (uart_eth_t *)at->port;
        at_send.dir = AT_TASK_TX;
        at_send.data = (void *)at;
        at_send.len = 0;
        xQueueSend(uart_eth->at_task_queue, &at_send, pdMS_TO_TICKS(0));
    }
    if (at->hAtTmr&&at->repeat==0){
        xTimerStop(at->hAtTmr,0);
        xTimerDelete(at->hAtTmr,0);
        at->hAtTmr = 0;
    }
}


static void atCmdAndWaitResponse(atCmd_t * at)
{
    uart_eth_t *uart_eth = (uart_eth_t *)at->port;
    at_response_t at_recv = {0};
    xQueueReset(uart_eth->at_rx_queue);
    uart_eth_send_frame(uart_eth, (uint8_t *)at->cmd, strlen(at->cmd), UART_ETH_PKG_TYPE_AT);
#if UART_ETH_DEBUG_LOG_ENABLE
    ESP_LOGI(TAG,"at cmd:%s",at->cmd);
#endif
    at->result =ESP_OK;
    size_t i;
    for (i = 0; i < 4; i++)
    {
        if(xQueueReceive(uart_eth->at_rx_queue, &at_recv, pdMS_TO_TICKS(at->timeout)) != pdPASS) {
            ESP_LOGW(TAG,"at response timeout:%s",at->cmd);
            at->result = ESP_ERR_TIMEOUT;
            break;
        }
        else{
            #if UART_ETH_DEBUG_LOG_ENABLE
                ESP_LOGI(TAG,"at RX len:%d,%s",at_recv.len,at_recv.data);
            #endif
            if (at->response != NULL && at->respLen > 0) {
                /* copy at most resp_len-1 bytes to leave space for null terminator */
                size_t copy_len = at_recv.len;
                if (copy_len >= at->respLen) {
                    copy_len = at->respLen - 1;
                }
                if (copy_len > 0) {
                    memcpy(at->response, at_recv.data, copy_len);
                }
                at->response[copy_len] = '\0';
            }
            else{
                at->response = (char *)at_recv.data;
            }
            if(!strstr((char *)at->response, "OK") && !strstr((char *)at->response, "ERROR")) {
                    continue;
            }
            if(at->expect == NULL || strlen(at->expect) == 0) {
                at->result = ESP_OK;
                break;
            }
            if(strstr(at->response,at->expect) == NULL) {
                at->result = ESP_FAIL;
            }
            break;
        }
    }
    if(i==4){
        at->result = ESP_FAIL;
    }
    xQueueReset(uart_eth->at_rx_queue);
    if( at->result == ESP_OK ) {
        at->repeat = 0;
        if(at->hAtTmr){
            xTimerStop(at->hAtTmr,0);
            xTimerDelete(at->hAtTmr,0);
            at->hAtTmr = 0;
        }
        #if UART_ETH_DEBUG_LOG_ENABLE
            ESP_LOGI(TAG,"response OK:%s",at->cmd);
        #endif
    }
    else {
        if(at->repeat>0 && at->interval >0) {
            if(at->hAtTmr == 0){
                at->hAtTmr = xTimerCreate("atcmd",pdMS_TO_TICKS(at->interval),pdTRUE,(void *) at,atCmdRepeatCb);
                if (at->hAtTmr != NULL) {
                    xTimerStart(at->hAtTmr, 0);
                }
            }
        }
        #if UART_ETH_DEBUG_LOG_ENABLE
            ESP_LOGW(TAG,"at response mismatch:%s",at->cmd);
        #endif
    }
}

static void _uart_at_task(void *arg)
{
    uart_eth_t *uart_eth = (uart_eth_t *)arg;
    register_uart_eth_at_urc_callback_internal(uart_eth,modem_at_urc_callback);
    while (1) {
        if (uart_eth->stop_flag) {
            break;
        }
        at_proc_t at_task_recv = {0};
        BaseType_t type = xQueueReceive(uart_eth->at_task_queue, &at_task_recv, pdMS_TO_TICKS(1000));
        if (type != pdPASS) {
            continue;
        }
        if(at_task_recv.dir == AT_TASK_TX) {
            atCmd_t *at = at_task_recv.data;
            atCmdAndWaitResponse(at);
            at->free_cnt--;
            if (at->respCb) {
                at->respCb(at);
            }
            if(at->free_cnt==0||at->result == ESP_OK){
            #if UART_ETH_DEBUG_LOG_ENABLE
                ESP_LOGI(TAG,"at cmd is done:%s",at->cmd);
            #endif
                free(at_task_recv.data);
            }
        }
        else if(at_task_recv.dir == AT_TASK_RX){
            uart_eth->urc_buf = at_task_recv.data;
            if(!strstr(uart_eth->urc_buf, "OK") && !strstr(uart_eth->urc_buf, "ERROR")) {
            #if UART_ETH_DEBUG_LOG_ENABLE
                ESP_LOGI(TAG,"at URC len:%d,%s",at_task_recv.len,uart_eth->urc_buf);
            #endif
                for(int i = 0; i < uart_eth->at_urc_cb_cnt; i++) {
                    if (uart_eth->at_urc_cb_fn[i]) {
                        uart_eth->at_urc_cb_fn[i](uart_eth->urc_buf);
                    }
                }
                if (uart_eth->at_urc_cb_fn[AT_CALLBACK_CNT]) {
                    uart_eth->at_urc_cb_fn[AT_CALLBACK_CNT](uart_eth);
                }
            }
            free(at_task_recv.data);
        }
    }
    ESP_LOGI(TAG, "uart at task exit");
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_AT_TASK_STOP_DONE);
    vTaskDelete(NULL);
}

static esp_err_t uart_eth_start(iot_eth_driver_t *driver)
{
    esp_err_t ret = ESP_OK;
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    uart_eth->stop_flag = false;
    #if CONFIG_LIBC_NEWLIB_NANO_FORMAT
    xTaskCreate(_uart_tx_task, "_uart_tx_task", 1280, uart_eth, 4, NULL);
    xTaskCreate(_uart_rx_task, "_uart_rx_task", 1280, uart_eth, 5, NULL);
    xTaskCreate(_uart_at_task, "_uart_at_task", 1536, uart_eth, 4, NULL);
    xTaskCreate(_uart_eth_task, "_uart_eth_task", 1280, uart_eth, 5, NULL);
    #else
    xTaskCreate(_uart_tx_task, "_uart_tx_task", 2048, uart_eth, 4, NULL);
    xTaskCreate(_uart_rx_task, "_uart_rx_task", 2048, uart_eth, 5, NULL);
    xTaskCreate(_uart_at_task, "_uart_at_task", 2048, uart_eth, 4, NULL);
    xTaskCreate(_uart_eth_task, "_uart_eth_task", 2048, uart_eth, 5, NULL);
    #endif
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_START);
    return ret;
}

static esp_err_t uart_eth_stop(iot_eth_driver_t *driver)
{
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    xEventGroupSetBits(uart_eth->event_group, UART_ETH_STOP);
    uint32_t events = xEventGroupWaitBits(uart_eth->event_group, UART_ETH_STOP_EVENT_ALL, pdTRUE, pdTRUE, pdMS_TO_TICKS(3000));
    if (events == 0) {
        ESP_LOGE(TAG, "UART ETH stop failed");
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

static esp_err_t uart_eth_init(iot_eth_driver_t *driver)
{
    esp_err_t ret = ESP_OK;
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);

    ret = uart_driver_install(uart_eth->config.uart_num, uart_eth->config.rx_buffer_size, 3072, 10, &uart_eth->uart_event_queue, uart_eth->config.intr_alloc_flags);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to install UART driver");

    uart_config_t uart_config = {
        .baud_rate = uart_eth->config.baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ret = uart_param_config(uart_eth->config.uart_num, &uart_config);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to configure UART");

    uart_set_rx_timeout(uart_eth->config.uart_num, 3);

    uart_set_rx_full_threshold(uart_eth->config.uart_num, 100);

    ret = uart_set_pin(uart_eth->config.uart_num, uart_eth->config.tx_io_num, uart_eth->config.rx_io_num, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to set UART pin");

    gpio_set_pull_mode(uart_eth->config.rx_io_num, GPIO_PULLUP_ONLY);

    uart_eth->event_group = xEventGroupCreate();
    ESP_GOTO_ON_FALSE(uart_eth->event_group != NULL, ESP_ERR_NO_MEM, exit, TAG, "Failed to create event group");

    uart_eth->at_rx_queue = xQueueCreate(10, sizeof(at_response_t));
    ESP_GOTO_ON_FALSE(uart_eth->at_rx_queue != NULL, ESP_ERR_NO_MEM, exit, TAG, "Failed to create AT queue");

    uart_eth->at_task_queue = xQueueCreate(20, sizeof(at_proc_t));
    ESP_GOTO_ON_FALSE( uart_eth->at_task_queue != NULL, ESP_ERR_NO_MEM, exit, TAG, "Failed to create AT process queue");

    uart_eth->uart_tx_queue = xQueueCreate(20, sizeof(uart_sent_t));
    ESP_GOTO_ON_FALSE(uart_eth->uart_tx_queue != NULL, ESP_ERR_NO_MEM, exit, TAG, "Failed to create uart tx queue");

    uart_eth->srdy_sem = xSemaphoreCreateBinary();
    ESP_GOTO_ON_FALSE(uart_eth->srdy_sem != NULL, ESP_ERR_NO_MEM, exit, TAG, "Failed to create SRDY semaphore");

    // Generate a MAC address for the interface
    esp_read_mac(uart_eth->mac_addr, ESP_MAC_ETH);
    uart_eth->mac_addr[5] ^= 0x01; // Make it unique from the default Ethernet MAC

    // Set 4G module MAC address by force 1c:ec:06:18:00:c1
    uint8_t eth_mac_addr[] = {0x1c, 0xec, 0x06, 0x18, 0x00, 0xc1};
    memcpy(uart_eth->eth_mac_addr, eth_mac_addr, 6);

    // Set MRDY and SRDY pins
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << uart_eth->config.mrdy_io_num),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ret = gpio_config(&io_conf);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to set MRDY pin");

    io_conf.pin_bit_mask = (1ULL << uart_eth->config.srdy_io_num);
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    io_conf.mode = GPIO_MODE_INPUT;

    ret = gpio_config(&io_conf);
    gpio_install_isr_service(ESP_INTR_FLAG_LEVEL3|ESP_INTR_FLAG_IRAM);
    gpio_isr_handler_add(uart_eth->config.srdy_io_num, uart_eth_srdy_isr_handler, (void *)uart_eth);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to set SRDY pin");

    uart_eth->mediator->on_stage_changed(uart_eth->mediator, IOT_ETH_STAGE_LL_INIT, NULL);
    ESP_LOGI(TAG, "UART ETH network interface init success");
    return ret;
exit:
    if (uart_eth->srdy_sem != NULL) {
        vSemaphoreDelete(uart_eth->srdy_sem);
    }    
    if (uart_eth->event_group != NULL) {
        vEventGroupDelete(uart_eth->event_group);
    }
    if (uart_eth->at_rx_queue != NULL) {
        vQueueDelete(uart_eth->at_rx_queue);
        uart_eth->at_rx_queue = NULL;
    }
    if (uart_eth->at_task_queue != NULL) {
        vQueueDelete(uart_eth->at_task_queue);
        uart_eth->at_task_queue = NULL;
    }
    if (uart_eth->uart_tx_queue != NULL) {
        vQueueDelete(uart_eth->uart_tx_queue);
        uart_eth->uart_tx_queue = NULL;
    }
    uart_driver_delete(uart_eth->config.uart_num);
    return ret;
}

static esp_err_t uart_eth_deinit(iot_eth_driver_t *driver)
{
    esp_err_t ret = ESP_OK;
    uart_eth_t *uart_eth = __containerof(driver, uart_eth_t, base);
    ret = uart_driver_delete(uart_eth->config.uart_num);
    ESP_RETURN_ON_ERROR(ret, TAG, "Failed to delete UART driver");
    if (uart_eth->srdy_sem != NULL) {
        vSemaphoreDelete(uart_eth->srdy_sem);
    }    
    if (uart_eth->event_group != NULL) {
        vEventGroupDelete(uart_eth->event_group);
    }
    if (uart_eth->at_rx_queue != NULL) {
        vQueueDelete(uart_eth->at_rx_queue);
        uart_eth->at_rx_queue = NULL;
    }
    if (uart_eth->at_task_queue != NULL) {
        vQueueDelete(uart_eth->at_task_queue);
        uart_eth->at_task_queue = NULL;
    }
    if (uart_eth->uart_tx_queue != NULL) {
        vQueueDelete(uart_eth->uart_tx_queue);
        uart_eth->uart_tx_queue = NULL;
    }
    if(uart_eth->modem_revision != NULL){
        free(uart_eth->modem_revision);
    }
    if (uart_eth) {
        free(uart_eth);
    }
    return ret;
}

esp_err_t iot_eth_new_uart_eth(const iot_uart_eth_config_t *config, iot_eth_driver_t **ret_handle)
{
    ESP_LOGI(TAG, "IOT UART ETH Version: %d.%d.%d", IOT_UART_ETH_VER_MAJOR, IOT_UART_ETH_VER_MINOR, IOT_UART_ETH_VER_PATCH);
    ESP_RETURN_ON_FALSE(config != NULL, ESP_ERR_INVALID_ARG, TAG, "config is NULL");
    ESP_RETURN_ON_FALSE(ret_handle != NULL, ESP_ERR_INVALID_ARG, TAG, "ret_handle is NULL");

    uart_eth_t *uart_eth = calloc(1, sizeof(uart_eth_t));
    ESP_RETURN_ON_FALSE(uart_eth != NULL, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for uart_eth_t");

    uart_eth->pin_ready = true;
    memcpy(&uart_eth->config, config, sizeof(iot_uart_eth_config_t));
    uart_eth->base.name = "uart_eth";
    uart_eth->base.init = uart_eth_init;
    uart_eth->base.set_mediator = uart_eth_set_mediator;
    uart_eth->base.deinit = uart_eth_deinit;
    uart_eth->base.start = uart_eth_start;
    uart_eth->base.stop = uart_eth_stop;
    uart_eth->base.transmit = uart_eth_transmit;
    uart_eth->base.get_addr = uart_eth_get_addr;

    *ret_handle = (iot_eth_driver_t *)&uart_eth->base;
    return ESP_OK;
}
