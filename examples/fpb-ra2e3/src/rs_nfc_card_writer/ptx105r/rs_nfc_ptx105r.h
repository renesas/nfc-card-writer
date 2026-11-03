/***********************************************************************************************************************
 * Copyright (c) 2026 Renesas Electronics Corporation and/or its affiliates
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * rs_nfc_ptx105r.h
 *
 * Hardware Abstraction Layer for the NFC Reader SBB.
 * Isolates the SBB business logic from the vendor-specific NFC stack
 * (currently: Renesas PTX105R, calling the PTX NFC SDK's ptxIoTRd_*
 * functions directly — no RM_NFC_READER_PTX FSP wrapper).
 *
 * Each function below is implemented directly by the PTX105R backend
 * (rs_nfc_ptx105r.c) and called directly by name — no function-
 * pointer vtable indirection.
 **********************************************************************************************************************/

#ifndef RS_NFC_PTX105R_H
#define RS_NFC_PTX105R_H

#include "rs_nfc_reader.h"
#include <stdint.h>
#include <stdbool.h>

/* Forward declarations — full definitions in ptxNDEF_T3TOP.h / ptxNDEF_T4TOP.h /
 * ptxNDEF_T5TOP.h (PTX SDK). Do NOT typedef here to avoid collision with the
 * SDK headers' own typedefs. We use the lean T3T/T4T/T5T NDEF-OP components
 * (not the generic ptxNDEF dispatcher) — see rs_nfc_ptx105r.c for why. */
struct ptxNDEF_T3TOP;
struct ptxNDEF_T4TOP;
struct ptxNDEF_T5TOP;

#ifdef __cplusplus
extern "C" {
#endif

/**********************************************************************************************************************
 * Discovery status
 **********************************************************************************************************************/
typedef enum e_rs_nfc_ptx_disc_status {
    RS_NFC_DISC_NO_CARD = 0,
    RS_NFC_DISC_CARD_ACTIVE,
    RS_NFC_DISC_RUNNING,
    RS_NFC_DISC_DONE,
} rs_nfc_ptx_disc_status_t;

/**********************************************************************************************************************
 * Activated card info (filled after activation)
 **********************************************************************************************************************/
#define RS_NFC_PTX_RX_BUF_SIZE   300U
#define RS_NFC_PTX_TX_BUF_SIZE   280U

typedef struct st_rs_nfc_ptx_card_info {
    rs_nfc_card_type_t card_type;
    ptxIoTRd_CardProtocol_t  protocol;
    uint8_t             uid[RS_NFC_UID_MAX_BYTES];
    uint8_t             uid_len;
} rs_nfc_ptx_card_info_t;

/**********************************************************************************************************************
 * PTX functions
 **********************************************************************************************************************/
rs_status_t rs_nfc_ptx_open(void);
rs_status_t rs_nfc_ptx_close(void);
bool rs_nfc_ptx_is_open(void);
rs_status_t rs_nfc_ptx_configure_discovery(rs_nfc_tech_mask_t tech_mask);
rs_status_t rs_nfc_ptx_start_discovery(void);
rs_status_t rs_nfc_ptx_stop_discovery(void);
rs_status_t rs_nfc_ptx_wait_for_card(uint32_t               timeout_ms,
                                      rs_nfc_ptx_disc_status_t * out_status);
rs_status_t rs_nfc_ptx_activate_card(rs_nfc_ptx_card_info_t * card_info);
rs_status_t rs_nfc_ptx_get_card_type(rs_nfc_card_type_t * out_type);
rs_status_t rs_nfc_ptx_get_uid(uint8_t * uid, uint8_t * uid_len);
void rs_nfc_ptx_sleep(uint32_t ms);
rs_status_t rs_nfc_ptx_data_exchange(const uint8_t * tx,
                                     uint32_t        tx_len,
                                     uint8_t       * rx,
                                     uint32_t      * rx_len);
rs_status_t rs_nfc_ptx_deactivate(void);
rs_status_t rs_nfc_ptx_get_system_state(uint8_t * out_state);
rs_status_t rs_nfc_ptx_get_last_rf_error(uint8_t * out_err);
void rs_nfc_ptx_wake_waiting_task(void);

/** Open the SDK T4T NDEF component. Call after activating an ISO-DEP
 *  (Type 4 Tag) card, before rs_ndef_read_card_info/WriteNDEF. */
rs_status_t rs_nfc_ptx_ndef_open(void);
/** Close the SDK T4T NDEF component (call after NDEF operations are done). */
void rs_nfc_ptx_ndef_close(void);
/** Get a pointer to the static ptxNDEF_T4TOP_t instance. Valid after ndef_open(). */
struct ptxNDEF_T4TOP * rs_nfc_ptx_get_ndef_comp(void);

/** Open the SDK T3T NDEF component. Call after activating a T3T
 *  (FeliCa / Type 3 Tag) card, before rs_ndef_read_card_info.
 *  Reads NFCID2 and MRTI timing values from the active card registry. */
rs_status_t rs_nfc_ptx_ndef_t3t_open(void);
/** Close the SDK T3T NDEF component (call after NDEF operations are done). */
void rs_nfc_ptx_ndef_t3t_close(void);
/** Get a pointer to the static ptxNDEF_T3TOP_t instance. Valid after ndef_t3t_open(). */
struct ptxNDEF_T3TOP * rs_nfc_ptx_get_ndef_t3t_comp(void);

/** Open the SDK T5T NDEF component. Call after activating a T5T
 *  (ISO 15693) card, before rs_ndef_read_card_info/WriteNDEF. */
rs_status_t rs_nfc_ptx_ndef_t5t_open(void);
/** Close the SDK T5T NDEF component (call after NDEF operations are done). */
void rs_nfc_ptx_ndef_t5t_close(void);
/** Get a pointer to the static ptxNDEF_T5TOP_t instance. Valid after ndef_t5t_open(). */
struct ptxNDEF_T5TOP * rs_nfc_ptx_get_ndef_t5t_comp(void);

/** Defined in rs_ndef_read.c — reads CC/NDEF/tag metadata into the result. */
rs_status_t rs_ndef_read_card_info(ptxIoTRd_CardProtocol_t protocol,
                                   rs_nfc_card_result_t  * result,
                                   uint32_t                max_ndef_bytes);

/** Defined in rs_ndef_read.c — locate the first NDEF Message TLV in a
 *  T2T / MIFARE Classic TLV area. Returns one of RS_NDEF_TLV_*; *off / *len
 *  are set for COMPLETE and PARTIAL. */
#define RS_NDEF_TLV_NONE       0u   /* Terminator TLV or non-TLV data: no NDEF       */
#define RS_NDEF_TLV_COMPLETE   1u   /* NDEF TLV fully inside the area                */
#define RS_NDEF_TLV_PARTIAL    2u   /* NDEF TLV starts but runs past the area        */
#define RS_NDEF_TLV_MORE       3u   /* area ended before any NDEF / Terminator TLV   */
uint8_t rs_ndef_tlv_find(const uint8_t * a, uint32_t got, uint32_t * off, uint32_t * len);

/** Defined in rs_ndef_read.c — walk a T2T/MIFARE-Classic style TLV area and
 *  copy the first NDEF Message TLV into result->ndef_data (area may alias
 *  result->ndef_data). */
rs_status_t rs_ndef_parse_tlv_area(const uint8_t        * area,
                                   uint32_t               got,
                                   rs_nfc_card_result_t * res,
                                   uint32_t               ndef_cap);

/**********************************************************************************************************************
 * MIFARE Classic support (Crypto1 in software over the PTX raw bit-exchange mode)
 **********************************************************************************************************************/
#ifndef RS_NFC_MFC_ENABLE
#define RS_NFC_MFC_ENABLE   1
#endif

/* Optional project key tried before the standard keys, e.g.
 * #define RS_NFC_MFC_USER_KEY { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 } */

/** SAK (SEL_RES) of the active Type-A card, 0 if none. */
uint8_t rs_nfc_ptx_get_sak(void);
/** ATQA (SENS_RES, 2 bytes as received) of the active Type-A card. */
void rs_nfc_ptx_get_atqa(uint8_t atqa[2]);
/** True when the active card is a MIFARE Classic (SAK 0x08/0x09/0x18/0x88...). */
bool rs_nfc_ptx_is_mfc(void);
/** Enable/disable raw bit-exchange mode (no HW parity/CRC). */
rs_status_t rs_nfc_ptx_bits_mode(bool enable);
/** Raw exchange: one parity byte (bit 0) per payload byte, in both directions. */
rs_status_t rs_nfc_ptx_bits_exchange(const uint8_t * tx,
                                     const uint8_t * tx_par,
                                     uint32_t        tx_len,
                                     uint8_t       * rx,
                                     uint8_t       * rx_par,
                                     uint32_t      * rx_len,
                                     uint32_t      * rx_bits);

/* Writer build: keep the Crypto1 session open after the read pass (no HALT)
 * so rs_mfc_write_ndef() can continue on the same activated card. */
#ifndef RS_NFC_MFC_HALT_AFTER_READ
#define RS_NFC_MFC_HALT_AFTER_READ   0
#endif

/** Defined in rs_mfc.c */
rs_status_t rs_mfc_read_ndef(rs_nfc_card_result_t * res, uint32_t ndef_cap);
rs_status_t rs_mfc_get_dump(uint8_t * tx, uint32_t * tx_len, uint8_t * rx, uint32_t * rx_len);
/** Write (ndef != NULL) or erase (ndef == NULL) the NDEF message on the
 *  MIFARE Classic just read by rs_mfc_read_ndef(); read-back verified. */
rs_status_t rs_mfc_write_ndef(const uint8_t * ndef, uint16_t ndef_len);

#ifdef __cplusplus
}
#endif

#endif /* RS_NFC_PTX105R_H */