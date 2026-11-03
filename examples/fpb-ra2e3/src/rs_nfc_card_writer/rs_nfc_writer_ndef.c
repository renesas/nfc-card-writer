/***********************************************************************************************************************
 * Copyright (c) 2026 Renesas Electronics Corporation and/or its affiliates
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * rs_nfc_writer_ndef.c
 *
 * NDEF message writing / erasing for NFC Forum Type 2 Tags (hand-rolled TLV
 * over raw ISO 14443-3 page writes) and Type 3 / Type 4 / Type 5 Tags (via the
 * PTX SDK's lean ptxNDEF_T3TOP / ptxNDEF_T4TOP / ptxNDEF_T5TOP components).
 * This is the write-side counterpart to the reader's rs_ndef_read.c and reuses
 * the exact same PTX105R backend accessors (rs_nfc_ptx_*), so the writer needs
 * no backend of its own.
 *
 * The card must already be activated (the caller runs inside the reader's
 * on_card_event callback, before deactivation). NO printing — status is
 * returned to the caller.
 **********************************************************************************************************************/

#include "rs_nfc_writer.h"
#include "rs_nfc_writer_ndef.h"
#include "rs_nfc_ptx105r.h"
#include "ptx_IOT_READER.h"
#include "ptxNDEF_T3TOP.h"
#include "ptxNDEF_T4TOP.h"
#include "ptxNDEF_T5TOP.h"
#include <string.h>
#include <stdint.h>

/***********************************************************************************************************************
 * Constants
 **********************************************************************************************************************/
#define RX_BUF_SIZE       RS_NFC_PTX_RX_BUF_SIZE

/* Type 2 Tag raw write parameters (ISO 14443-3A). */
#define T2T_WRITE_CMD     0xA2u   /* WRITE command opcode                  */
#define T2T_PAGE_BYTES    4u      /* a T2T page/block is 4 bytes           */
#define T2T_FIRST_BLOCK   4u      /* user data area starts at block 4      */
#define T2T_NDEF_TLV_TAG  0x03u   /* NDEF Message TLV tag                  */
#define T2T_TERM_TLV_TAG  0xFEu   /* Terminator TLV tag                    */

/***********************************************************************************************************************
 * Type 2 Tag NDEF Write — hand-rolled TLV over raw page writes
 **********************************************************************************************************************/

static rs_status_t write_t2t_ndef (const uint8_t * ndef, uint16_t ndef_len)
{
    /* NDEF Message TLV: 0x03 <len> <message ...> 0xFE (terminator).
     * Only the short (1-byte length) form is supported, matching
     * RS_NFC_WRITE_MAX_BYTES (< 255). */
    uint8_t  tlv[2u + RS_NFC_WRITE_MAX_BYTES + 1u];
    uint16_t tlv_len = 0u;

    if (ndef_len > RS_NFC_WRITE_MAX_BYTES)
    {
        return RS_ERR_INVALID_CFG;
    }

    tlv[tlv_len++] = T2T_NDEF_TLV_TAG;
    tlv[tlv_len++] = (uint8_t) ndef_len;

    if ((ndef_len > 0u) && (NULL != ndef))
    {
        (void) memcpy(&tlv[tlv_len], ndef, ndef_len);
        tlv_len = (uint16_t) (tlv_len + ndef_len);
    }

    tlv[tlv_len++] = T2T_TERM_TLV_TAG;

    /* Write the TLV to the tag one 4-byte page at a time, starting at block 4. */
    uint8_t  cmd[2u + T2T_PAGE_BYTES];
    uint8_t  rx[RX_BUF_SIZE];
    uint16_t offset = 0u;
    uint16_t block  = T2T_FIRST_BLOCK;

    while (offset < tlv_len)
    {
        uint16_t remaining = (uint16_t) (tlv_len - offset);
        uint8_t  chunk     = (remaining >= T2T_PAGE_BYTES) ? T2T_PAGE_BYTES
                                                           : (uint8_t) remaining;

        cmd[0] = T2T_WRITE_CMD;
        cmd[1] = (uint8_t) block;
        (void) memset(&cmd[2], 0, T2T_PAGE_BYTES);      /* pad short final page */
        (void) memcpy(&cmd[2], &tlv[offset], chunk);

        uint32_t    rx_len = RX_BUF_SIZE;
        rs_status_t st     = rs_nfc_ptx_data_exchange(cmd, sizeof(cmd), rx, &rx_len);

        if (RS_OK != st)
        {
            return RS_ERR_INTERNAL;
        }

        offset = (uint16_t) (offset + chunk);

        if (block >= 0xFFu)         /* single-byte block address exhausted */
        {
            break;
        }
        block++;
    }

    return RS_OK;
}

/***********************************************************************************************************************
 * Type 4 Tag NDEF Write — via PTX SDK ptxNDEF_T4TOP component
 **********************************************************************************************************************/

static rs_status_t write_t4t_ndef (const uint8_t * ndef, uint16_t ndef_len)
{
    rs_status_t st = rs_nfc_ptx_ndef_open();

    if (RS_OK != st)
    {
        return st;
    }

    struct ptxNDEF_T4TOP * t4t = rs_nfc_ptx_get_ndef_comp();

    /* CheckMessage discovers the NDEF file / capacity before writing. */
    ptxStatus_t ptx_st = ptxNDEF_T4TOpCheckMessage(t4t);

    if (ptxStatus_Success != ptx_st)
    {
        rs_nfc_ptx_ndef_close();

        return RS_ERR_NOT_FOUND;
    }

    uint32_t wlen = ((NULL != ndef) && (ndef_len > 0u)) ? (uint32_t) ndef_len : 0u;

    ptx_st = ptxNDEF_T4TOpWriteMessage(t4t, (uint8_t *) (uintptr_t) ndef, wlen);

    rs_nfc_ptx_ndef_close();

    return (ptxStatus_Success == ptx_st) ? RS_OK : RS_ERR_INTERNAL;
}

/***********************************************************************************************************************
 * Type 5 Tag NDEF Write — via PTX SDK ptxNDEF_T5TOP component
 **********************************************************************************************************************/

static rs_status_t write_t5t_ndef (const uint8_t * ndef, uint16_t ndef_len)
{
    rs_status_t st = rs_nfc_ptx_ndef_t5t_open();

    if (RS_OK != st)
    {
        return st;
    }

    struct ptxNDEF_T5TOP * t5t = rs_nfc_ptx_get_ndef_t5t_comp();

    ptxStatus_t ptx_st = ptxNDEF_T5TOpCheckMessage(t5t);

    if (ptxStatus_Success != ptx_st)
    {
        rs_nfc_ptx_ndef_t5t_close();

        return RS_ERR_NOT_FOUND;
    }

    uint32_t wlen = ((NULL != ndef) && (ndef_len > 0u)) ? (uint32_t) ndef_len : 0u;

    ptx_st = ptxNDEF_T5TOpWriteMessage(t5t, (uint8_t *) (uintptr_t) ndef, wlen);

    rs_nfc_ptx_ndef_t5t_close();

    return (ptxStatus_Success == ptx_st) ? RS_OK : RS_ERR_INTERNAL;
}

/***********************************************************************************************************************
 * Type 3 Tag NDEF Write — via PTX SDK ptxNDEF_T3TOP component
 **********************************************************************************************************************/

static rs_status_t write_t3t_ndef (const uint8_t * ndef, uint16_t ndef_len)
{
    rs_status_t st = rs_nfc_ptx_ndef_t3t_open();

    if (RS_OK != st)
    {
        return st;
    }

    struct ptxNDEF_T3TOP * t3t = rs_nfc_ptx_get_ndef_t3t_comp();

    ptxStatus_t ptx_st = ptxNDEF_T3TOpCheckMessage(t3t);

    if (ptxStatus_Success != ptx_st)
    {
        rs_nfc_ptx_ndef_t3t_close();

        return RS_ERR_NOT_FOUND;
    }

    uint32_t wlen = ((NULL != ndef) && (ndef_len > 0u)) ? (uint32_t) ndef_len : 0u;

    ptx_st = ptxNDEF_T3TOpWriteMessage(t3t, (uint8_t *) (uintptr_t) ndef, wlen);

    rs_nfc_ptx_ndef_t3t_close();

    return (ptxStatus_Success == ptx_st) ? RS_OK : RS_ERR_INTERNAL;
}

/***********************************************************************************************************************
 * Public (module-internal) dispatch
 **********************************************************************************************************************/

rs_status_t rs_nfc_writer_ndef_write (ptxIoTRd_CardProtocol_t protocol,
                                      const uint8_t         * ndef,
                                      uint16_t                ndef_len)
{
    switch (protocol)
    {
        case Prot_T2T:
            return write_t2t_ndef(ndef, ndef_len);

        case Prot_ISODEP:
            return write_t4t_ndef(ndef, ndef_len);

        case Prot_T5T:
            return write_t5t_ndef(ndef, ndef_len);

        case Prot_T3T:
            return write_t3t_ndef(ndef, ndef_len);

        case Prot_Undefined:
        default:
            return RS_ERR_INVALID_CFG;
    }
}

rs_status_t rs_nfc_writer_ndef_erase (ptxIoTRd_CardProtocol_t protocol)
{
    /* Erasing == writing a zero-length NDEF message. */
    return rs_nfc_writer_ndef_write(protocol, RS_NFC_WRITE_PAYLOAD_NONE, RS_NFC_WRITE_LEN_NONE);
}

/***********************************************************************************************************************
 * Read-back verification (MRD §5.5 step 6)
 *
 * Re-reads the tag with the reader's own NDEF read (rs_ndef_read_card_info,
 * the same code that produced the card result) and compares the message.
 * An erase (ndef == NULL / ndef_len == 0) must read back an empty message.
 **********************************************************************************************************************/

rs_status_t rs_nfc_writer_ndef_verify (ptxIoTRd_CardProtocol_t protocol,
                                       const uint8_t         * ndef,
                                       uint16_t                ndef_len)
{
    /* Read-back result: static (~0.9 KB) so the deep write + verify call
     * chain inside the reader's card event does not need it on the stack. */
    static rs_nfc_card_result_t s_readback;

    uint16_t want = ((NULL != ndef) && (ndef_len > 0u)) ? ndef_len : 0u;

    switch (protocol)
    {
        case Prot_T2T:
        case Prot_ISODEP:
        case Prot_T5T:
        case Prot_T3T:
            break;

        case Prot_Undefined:
        default:
            return RS_ERR_INVALID_CFG;
    }

    (void) memset(&s_readback, 0, sizeof(s_readback));

    if (RS_OK != rs_ndef_read_card_info(protocol, &s_readback, (uint32_t) RS_NFC_NDEF_MAX_BYTES))
    {
        return RS_ERR_NOT_FOUND;            /* tag could not be re-read */
    }

    uint16_t have = s_readback.ndef_present ? s_readback.ndef_len : 0u;

    return ((have == want) && ((0u == want) || (0 == memcmp(s_readback.ndef_data, ndef, want))))
           ? RS_OK : RS_ERR_INTERNAL;
}
