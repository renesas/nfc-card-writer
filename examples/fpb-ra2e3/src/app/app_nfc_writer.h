/***********************************************************************************************************************
 * Copyright (c) 2026 Renesas Electronics Corporation and/or its affiliates
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Project     : PTX1K
 * Module      : IOT_WRITER Demo
 * File        : app_nfc_writer.h
 *
 * Description : Interactive NFC card writer demo. A small CLI over the
 *               console_io UART drives the NFC Writer SBB
 *               (read / erase / write NDEF).
 **********************************************************************************************************************/

#ifndef APP_NFC_WRITER_H_
#define APP_NFC_WRITER_H_

#include "hal_data.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ####################################################################################################################
 * DEFINES
 * ####################################################################################################################
 */

/* Enable on-board LED feedback (comment out to disable LED code entirely). */
#define APP_NFC_WRITER_LED_EN

#define APP_NFC_WRITER_SEPARATOR_TOP "=========== DATA EXCHANGE ================\r\n"
#define APP_NFC_WRITER_SEPARATOR_BOT "==========================================\r\n"

#if defined(APP_NFC_WRITER_LED_EN)
#define APP_NFC_WRITER_LED_1         LED1
#define APP_NFC_WRITER_LED_2         LED2_PMOD1_GPIO9
#endif /* APP_NFC_WRITER_LED_EN */

/**
 * \brief NFC Writer application entry point.
 *
 * Runs the interactive command loop (read / erase / write / help) forever,
 * driving the NFC Writer SBB for each command.
 */
void app_nfc_writer_entry(void);

#ifdef __cplusplus
}
#endif

#endif /* Guard */
