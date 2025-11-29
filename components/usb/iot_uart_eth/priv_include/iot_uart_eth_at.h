/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "stdint.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    AT_ERROR = 0,
    AT_1,
    AT_ECRST,
    AT_2,
    AT_ECNETCFG_Q,
    AT_ECPCFG,
    AT_ECURC,
    AT_COLP,
    AT_CEREG_S,
    AT_ECNETCFG_S,
    AT_W,
    AT_CGMR,
    AT_CGSN_S1,
    AT_CPIN_Q,
    AT_ECICCID,
    AT_CEREG_Q,
    AT_ECNETDEVCTL,
    AT_CIREG_Q,
    AT_MAX_VAL=255,
};

typedef struct {
    char *cmd;
    char *expect;
    int repeat;
    int interval;
    uint16_t match;
    uint16_t mismatch;
} at_chat_t;


enum {
    AT_TASK_RX = 1,
    AT_TASK_TX = 2,
};

typedef void (*atRespCb_Func)(void *);

typedef struct {
char *cmd;
char *expect;
char * response;
uint32_t respLen;
uint32_t timeout;
uint32_t interval;
int repeat;
int free_cnt;
atRespCb_Func respCb;
SemaphoreHandle_t resp_sem;
void *port;
int result;
TimerHandle_t  hAtTmr;
}atCmd_t;



#ifdef __cplusplus
}
#endif
