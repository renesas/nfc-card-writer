/**
 * rs_mfc.c
 *
 * MIFARE Classic (1K / 4K / Mini) read + NDEF write/erase support for the NFC
 * Reader / Writer SBBs (writer project copy of the reader's rs_mfc_read.c,
 * extended with rs_mfc_write_ndef()).
 *
 * MIFARE Classic cards activate like a Type 2 Tag (ISO 14443-3A, no ISO-DEP),
 * but every memory access must be preceded by a Crypto1 mutual
 * authentication with a sector key, and all traffic after that is encrypted
 * (including the parity bits). A plain T2T READ (0x30 nn) is therefore
 * answered with a NAK / silence and the card drops back to IDLE - which is
 * exactly the "RF-Exchange failed" symptom seen on 4-byte-UID cards.
 *
 * The PTX105R does not do Crypto1 in hardware, but the PTX SDK exposes a
 * raw "bits exchange" (CLT) mode in which host software supplies every
 * payload byte AND its parity bit, with CRC/parity generation disabled in
 * the chip. Crypto1 is run here in software on top of that.
 *
 * Only authentication with KNOWN keys is performed (MAD key, NFC Forum
 * NDEF key, transport key, plus an optional project key). The NDEF message
 * is located through the MAD (MIFARE Application Directory, AN10787) and
 * read according to the NFC Forum "MIFARE Classic as NFC Type MIFARE
 * Classic Tag" mapping (AN1304).
 *
 * The Crypto1 core follows the public reference description (crapto1,
 * "Dismantling MIFARE Classic", Garcia et al. 2008).
 */

#include "rs_nfc_reader.h"
#include "rs_nfc_ptx105r.h"
#include <string.h>

#if RS_NFC_MFC_ENABLE

/***********************************************************************************************************************
 * Keys
 **********************************************************************************************************************/
#define MFC_KEY_LEN        6u
#define MFC_CMD_AUTH_A     0x60u
#define MFC_CMD_READ       0x30u
#define MFC_CMD_HALT       0x50u
#define MFC_CMD_WRITE      0xA0u

#ifndef RS_NFC_MFC_HALT_AFTER_READ
#define RS_NFC_MFC_HALT_AFTER_READ   1
#endif
#define MFC_ACK            0x0Au

static const uint8_t g_mfc_keys[][MFC_KEY_LEN] =
{
#ifdef RS_NFC_MFC_USER_KEY
    RS_NFC_MFC_USER_KEY,                      /* project-specific key (tried first) */
#endif
    { 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5 },   /* MAD sector key A (AN10787)         */
    { 0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7 },   /* NFC Forum NDEF sector key A        */
    { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF },   /* factory / transport key            */
};

#define MFC_NUM_KEYS   ((uint8_t) (sizeof(g_mfc_keys) / sizeof(g_mfc_keys[0])))

/***********************************************************************************************************************
 * Crypto1
 **********************************************************************************************************************/
typedef struct st_crypto1 {
    uint32_t odd;
    uint32_t even;
} crypto1_t;

#define LF_POLY_ODD    (0x29CE5Cu)
#define LF_POLY_EVEN   (0x870804u)
#define BIT(x, n)      ((uint32_t) ((x) >> (n)) & 1u)
#define BEBIT(x, n)    BIT((x), (n) ^ 24u)

static uint8_t parity32 (uint32_t x)
{
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;

    return (uint8_t) BIT(0x6996u, x & 0xFu);
}

/* ISO 14443-A odd parity bit of a byte */
static uint8_t odd_parity8 (uint8_t b)
{
    return (uint8_t) (parity32(b) ^ 1u);
}

static uint8_t c1_filter (uint32_t x)
{
    uint32_t f;

    f  = (0xF22C0u >> (x         & 0xFu)) & 16u;
    f |= (0x6C9C0u >> ((x >> 4)  & 0xFu)) &  8u;
    f |= (0x3C8B0u >> ((x >> 8)  & 0xFu)) &  4u;
    f |= (0x1E458u >> ((x >> 12) & 0xFu)) &  2u;
    f |= (0x0D938u >> ((x >> 16) & 0xFu)) &  1u;

    return (uint8_t) BIT(0xEC57E80Au, f);
}

static void c1_init (crypto1_t * s, const uint8_t key[MFC_KEY_LEN])
{
    s->odd  = 0u;
    s->even = 0u;

    /* key is big-endian (key[0] = MSB); bit n of the 48-bit value */
    for (int i = 47; i > 0; i -= 2)
    {
        uint32_t n_odd  = (uint32_t) (i - 1) ^ 7u;
        uint32_t n_even = (uint32_t) i ^ 7u;
        s->odd  = (s->odd  << 1) | BIT(key[5u - (n_odd  >> 3)], n_odd  & 7u);
        s->even = (s->even << 1) | BIT(key[5u - (n_even >> 3)], n_even & 7u);
    }
}

static uint8_t c1_bit (crypto1_t * s, uint8_t in, uint8_t is_encrypted)
{
    uint8_t  ret    = c1_filter(s->odd);
    uint32_t feedin = (uint32_t) (ret & is_encrypted);

    feedin ^= (uint32_t) in;
    feedin ^= LF_POLY_ODD  & s->odd;
    feedin ^= LF_POLY_EVEN & s->even;
    s->even = (s->even << 1) | parity32(feedin);

    uint32_t t = s->odd;
    s->odd  = s->even;
    s->even = t;

    return ret;
}

static uint8_t c1_byte (crypto1_t * s, uint8_t in, uint8_t is_encrypted)
{
    uint8_t ret = 0u;

    for (uint8_t i = 0u; i < 8u; i++)
    {
        ret |= (uint8_t) (c1_bit(s, (uint8_t) BIT(in, i), is_encrypted) << i);
    }

    return ret;
}

/* 32-bit word, MSB byte first on air, each byte LSB first (BEBIT ordering) */
static uint32_t c1_word (crypto1_t * s, uint32_t in, uint8_t is_encrypted)
{
    uint32_t ret = 0u;

    for (uint32_t i = 0u; i < 32u; i++)
    {
        ret |= (uint32_t) c1_bit(s, (uint8_t) BEBIT(in, i), is_encrypted) << (i ^ 24u);
    }

    return ret;
}

static uint32_t swap32 (uint32_t x)
{
    return (x >> 24) | ((x >> 8) & 0xFF00u) | ((x << 8) & 0xFF0000u) | (x << 24);
}

/* Tag PRNG successor (16-bit LFSR x^16+x^14+x^13+x^11+1) */
static uint32_t prng_successor (uint32_t x, uint32_t n)
{
    x = swap32(x);

    while (n--)
    {
        x = (x >> 1) | (((x >> 16) ^ (x >> 18) ^ (x >> 19) ^ (x >> 21)) << 31);
    }

    return swap32(x);
}

static uint32_t be32 (const uint8_t * p)
{
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

/***********************************************************************************************************************
 * ISO 14443-A CRC_A
 **********************************************************************************************************************/
static void crc_a_append (uint8_t * buf, uint8_t len)
{
    uint16_t crc = 0x6363u;

    for (uint8_t i = 0u; i < len; i++)
    {
        uint8_t b = (uint8_t) (buf[i] ^ (uint8_t) crc);
        b   = (uint8_t) (b ^ (uint8_t) (b << 4));
        crc = (uint16_t) ((crc >> 8) ^ ((uint16_t) b << 8) ^ ((uint16_t) b << 3) ^ (b >> 4));
    }

    buf[len]      = (uint8_t) crc;
    buf[len + 1u] = (uint8_t) (crc >> 8);
}

/***********************************************************************************************************************
 * Session state
 **********************************************************************************************************************/
typedef struct st_mfc_session {
    crypto1_t cs;
    uint32_t  uid32;          /* UID used in authentication (last 4 bytes) */
    bool      authed;
    bool      block0_valid;
    uint8_t   last_key;       /* index of the key tried first */
    uint16_t  ndef_map;       /* bit s = sector s holds NDEF (from the MAD)     */
    bool      have_mad;       /* MAD with NDEF AIDs found in sector 0           */
#if RS_NFC_BUILD_RAW_EXCHANGE
    uint8_t   dump_blk;       /* first data block captured in dump[48..63] */
    uint8_t   dump_len;       /* 0, 48 (sector 0) or 64 */
    uint8_t   dump[64];       /* blocks 0,1,2 + first data block (diagnostics) */
#endif
} mfc_session_t;

static mfc_session_t g_mfc;

/* Keys that worked last time (sector 0 / data sectors). Kept across reads so
 * repeated taps of the same kind of card authenticate at the first try. */
static uint8_t g_key_sector0 = MFC_NUM_KEYS - 3u;   /* MAD key   */
static uint8_t g_key_data    = MFC_NUM_KEYS - 2u;   /* NDEF key  */

/* Bit 0: g_key_sector0, bit 1: g_key_data proven on the current card (UID
 * g_key_uid). A proven key is never rotated away: at the edge of the field
 * a login usually fails for lack of energy, not because the key is wrong. */
static uint8_t  g_key_ok  = 0u;
static uint32_t g_key_uid = 0u;

/* Consecutive clear rejections (nonce received, no valid aT) of a proven
 * key. After MFC_KEY_REJECT_MAX the proof is dropped, so a card whose keys
 * were changed (e.g. re-formatted) is still found without a power cycle. */
#define MFC_KEY_REJECT_MAX   2u
static uint8_t  g_key_rej[2];

/* Last "Writeable" result for card g_key_uid: 0 = unknown, 1 = no, 2 = yes.
 * Used when the trailer read fails (RF glitch) so the flag does not flip. */
static uint8_t  g_wr_cache = 0u;

#define MFC_FRAME_MAX   20u

/* Encrypt n bytes for transmission. When feed != 0 the plaintext is also
 * shifted into the LFSR (only used for the reader nonce nR). */
static void mfc_encrypt (const uint8_t * in, uint8_t * out, uint8_t * par, uint8_t n, uint8_t feed)
{
    for (uint8_t i = 0u; i < n; i++)
    {
        out[i] = (uint8_t) (c1_byte(&g_mfc.cs, feed ? in[i] : 0u, 0u) ^ in[i]);
        par[i] = (uint8_t) (c1_filter(g_mfc.cs.odd) ^ odd_parity8(in[i]));
    }
}

static rs_status_t mfc_xchg (const uint8_t * tx, const uint8_t * tx_par, uint8_t tx_len,
                             uint8_t * rx, uint32_t * rx_len, uint32_t * rx_bits)
{
    uint8_t rx_par[MFC_FRAME_MAX];

    *rx_len = MFC_FRAME_MAX;

    return rs_nfc_ptx_bits_exchange(tx, tx_par, tx_len, rx, rx_par, rx_len, rx_bits);
}

/* Send a 2-byte command (+CRC). Encrypted if a session is active. */
static rs_status_t mfc_send_cmd (uint8_t cmd, uint8_t arg, uint8_t * rx, uint32_t * rx_len, uint32_t * rx_bits)
{
    uint8_t plain[4];
    uint8_t tx[4];
    uint8_t par[4];

    plain[0] = cmd;
    plain[1] = arg;
    crc_a_append(plain, 2u);

    if (g_mfc.authed)
    {
        mfc_encrypt(plain, tx, par, 4u, 0u);
    }
    else
    {
        for (uint8_t i = 0u; i < 4u; i++)
        {
            tx[i]  = plain[i];
            par[i] = odd_parity8(plain[i]);
        }
    }

    return mfc_xchg(tx, par, 4u, rx, rx_len, rx_bits);
}

/***********************************************************************************************************************
 * Authentication (key A). Supports first and nested authentication.
 **********************************************************************************************************************/
static rs_status_t mfc_auth (uint8_t block, const uint8_t key[MFC_KEY_LEN])
{
    uint8_t  rx[MFC_FRAME_MAX];
    uint32_t rx_len  = 0u;
    uint32_t rx_bits = 0u;
    bool     nested  = g_mfc.authed;

    rs_status_t st = mfc_send_cmd(MFC_CMD_AUTH_A, block, rx, &rx_len, &rx_bits);

    g_mfc.authed = false;

    if ((RS_OK != st) || (4u != rx_len))
    {
        RS_LOG("MFC b%u: no nonce (st=%d len=%u bits=%u)",
               (unsigned) block, (int) st, (unsigned) rx_len, (unsigned) rx_bits);

        return RS_ERR_TIMEOUT;        /* no tag nonce: RF / energy problem, not the key */
    }

    uint32_t nt = be32(rx);

    c1_init(&g_mfc.cs, key);

    if (nested)
    {
        /* nested: tag nonce arrives encrypted under the new key */
        nt = c1_word(&g_mfc.cs, nt ^ g_mfc.uid32, 1u) ^ nt;
    }
    else
    {
        (void) c1_word(&g_mfc.cs, nt ^ g_mfc.uid32, 0u);
    }

    /* {nR}{aR}: reader nonce (any value) + suc64(nT) */
    uint8_t  plain[8] = { 0x5Au, 0x3Cu, 0xC3u, 0xA5u, 0u, 0u, 0u, 0u };
    uint8_t  tx[8];
    uint8_t  par[8];
    uint32_t ar = prng_successor(nt, 64u);

    plain[4] = (uint8_t) (ar >> 24);
    plain[5] = (uint8_t) (ar >> 16);
    plain[6] = (uint8_t) (ar >> 8);
    plain[7] = (uint8_t) ar;

    mfc_encrypt(&plain[0], &tx[0], &par[0], 4u, 1u);
    mfc_encrypt(&plain[4], &tx[4], &par[4], 4u, 0u);

    st = mfc_xchg(tx, par, 8u, rx, &rx_len, &rx_bits);

    if ((RS_OK != st) || (4u != rx_len))
    {
        RS_LOG("MFC b%u: key rejected", (unsigned) block);

        return RS_ERR_CRED_INVALID;   /* wrong key: tag stays silent */
    }

    /* {aT} must decrypt to suc96(nT) */
    uint32_t at = be32(rx) ^ c1_word(&g_mfc.cs, 0u, 0u);

    if (at != prng_successor(nt, 96u))
    {
        return RS_ERR_CRED_INVALID;
    }

    g_mfc.authed = true;

    return RS_OK;
}

/* Authenticate with the preferred key only. A failed login leaves the tag in
 * IDLE; instead of re-selecting it here (the SDK's SLEEP deactivation blocks
 * up to 3 s waiting for a notification), RS_ERR_READ_FAIL is returned and
 * the event loop restarts discovery (field reset, ~0.1 s). The preference
 * moves to the next key only when the tag rejected the key (nonce received,
 * no valid aT) and the key has not been proven on this card. */
static rs_status_t mfc_auth_pref (uint8_t block, uint8_t * key_pref)
{
    rs_status_t st = mfc_auth(block, g_mfc_keys[*key_pref]);

    uint8_t i   = (uint8_t) ((key_pref == &g_key_sector0) ? 0u : 1u);
    uint8_t bit = (uint8_t) (1u << i);

    if (RS_OK == st)
    {
        g_key_ok    |= bit;
        g_key_rej[i] = 0u;

        return RS_OK;
    }

    /* Rotate only when the tag answered and rejected the key (nonce received,
     * no valid aT) - never on a silent tag. A proven key needs
     * MFC_KEY_REJECT_MAX rejections in a row before it is given up. */
    if (RS_ERR_CRED_INVALID == st)
    {
        if (0u != (g_key_ok & bit))
        {
            if (++g_key_rej[i] < MFC_KEY_REJECT_MAX)
            {
                return RS_ERR_READ_FAIL;
            }

            g_key_ok &= (uint8_t) ~bit;
        }

        g_key_rej[i] = 0u;
        *key_pref    = (uint8_t) ((*key_pref + 1u) % MFC_NUM_KEYS);
    }

    return RS_ERR_READ_FAIL;
}

static rs_status_t mfc_read_block (uint8_t block, uint8_t out[16])
{
    uint8_t  rx[MFC_FRAME_MAX];
    uint32_t rx_len  = 0u;
    uint32_t rx_bits = 0u;

    rs_status_t st = mfc_send_cmd(MFC_CMD_READ, block, rx, &rx_len, &rx_bits);

    if ((RS_OK != st) || (18u != rx_len))
    {
        g_mfc.authed = false;   /* NAK / error: tag is back in IDLE */

        return RS_ERR_READ_FAIL;
    }

    for (uint8_t i = 0u; i < 18u; i++)
    {
        rx[i] = (uint8_t) (c1_byte(&g_mfc.cs, 0u, 0u) ^ rx[i]);
    }

    uint8_t crc_chk[18];
    (void) memcpy(crc_chk, rx, 16u);
    crc_a_append(crc_chk, 16u);

    if ((crc_chk[16] != rx[16]) || (crc_chk[17] != rx[17]))
    {
        return RS_ERR_READ_FAIL;
    }

    (void) memcpy(out, rx, 16u);

    return RS_OK;
}

/* True once the TLV area holds a complete NDEF TLV, a Terminator TLV, or
 * data that is not a TLV area at all: no need to read further sectors. */
static bool tlv_complete (const uint8_t * a, uint32_t got)
{
    uint32_t off;
    uint32_t len;
    uint8_t  r = rs_ndef_tlv_find(a, got, &off, &len);

    return (RS_NDEF_TLV_COMPLETE == r) || (RS_NDEF_TLV_NONE == r);
}

/* Authenticate the sector at `base` and read `n` consecutive blocks into
 * `out`. Any failure ends this pass (the tag is IDLE afterwards). */
static rs_status_t mfc_read_sector (uint8_t base, uint8_t n, uint8_t * out, uint8_t * key_pref)
{
    rs_status_t st = mfc_auth_pref(base, key_pref);

    uint8_t b;

    for (b = 0u; (b < n) && (RS_OK == st); b++)
    {
        st = mfc_read_block((uint8_t) (base + b), &out[16u * b]);
    }

    if ((RS_OK != st) && (0u != b))
    {
        RS_LOG("MFC b%u: read failed", (unsigned) (base + b - 1u));
    }

    return st;
}

static bool is_ndef_aid (const uint8_t * aid)
{
    /* NFC Forum AID 0x03E1; accept either byte order seen in the field */
    return ((0x03u == aid[0]) && (0xE1u == aid[1])) || ((0xE1u == aid[0]) && (0x03u == aid[1]));
}

/***********************************************************************************************************************
 * Public (module-internal) API
 **********************************************************************************************************************/

rs_status_t rs_mfc_read_ndef (rs_nfc_card_result_t * res, uint32_t ndef_cap)
{
    uint8_t     blk[16];
    uint16_t    ndef_map = 0u;     /* bit s = sector s carries NDEF */
    rs_status_t st;

    (void) memset(&g_mfc, 0, sizeof(g_mfc));

    switch (rs_nfc_ptx_get_sak())
    {
        case 0x09u: res->tag_type_name = "MIFARE Classic Mini"; break;
        case 0x18u: res->tag_type_name = "MIFARE Classic 4K";   break;
        default:    res->tag_type_name = "MIFARE Classic 1K";   break;
    }

    /* Authentication uses the last 4 UID bytes (4-, 7- or 10-byte NFCID1) */
    if (res->uid_len < 4u)
    {
        return RS_ERR_CARD_UNSUPPORTED;
    }

    g_mfc.uid32 = be32(&res->uid[res->uid_len - 4u]);

    if (g_mfc.uid32 != g_key_uid)
    {
        g_key_uid    = g_mfc.uid32;   /* another card: keys have to be proven again */
        g_key_ok     = 0u;
        g_key_rej[0] = 0u;
        g_key_rej[1] = 0u;
        g_wr_cache   = 0u;
    }

    if (RS_OK != rs_nfc_ptx_bits_mode(true))
    {
        return RS_ERR_CARD_UNSUPPORTED;
    }

    /* ---- Sector 0: manufacturer block + MAD (blocks 0..2) ---- */
    uint8_t * s0 = &res->ndef_data[0];   /* scratch, overwritten below */

    st = mfc_read_sector(0u, 3u, s0, &g_key_sector0);

    if (RS_OK == st)
    {
#if RS_NFC_BUILD_RAW_EXCHANGE
        (void) memcpy(g_mfc.dump, s0, 48u);
        g_mfc.dump_len     = 48u;
#endif
        g_mfc.block0_valid = true;

        /* MAD1: s0[16]=CRC, s0[17]=info, AID of sector s at s0[16 + 2s] */
        for (uint8_t s = 1u; s < 16u; s++)
        {
            if (is_ndef_aid(&s0[16u + (2u * s)]))
            {
                ndef_map |= (uint16_t) (1u << s);
            }
        }
    }
    else
    {
        (void) rs_nfc_ptx_bits_mode(false);

        return st;   /* wrong key / weak field: retried via rediscovery */
    }

    bool have_mad = (0u != ndef_map);

    g_mfc.have_mad = have_mad;
    g_mfc.ndef_map = ndef_map;

    if (have_mad)
    {
        for (uint8_t s = 1u; s < 16u; s++)
        {
            res->data_area_size += (ndef_map & (1u << s)) ? 48u : 0u;
        }
    }
    else
    {
        /* No (readable) MAD: probe the data sectors in order anyway */
        ndef_map = 0xFFFEu;
    }

    /* ---- NDEF sectors: collect the TLV area into res->ndef_data ---- */
    st = RS_OK;
    uint32_t got      = 0u;
    uint8_t  trailer  = 0u;

    for (uint8_t s = 1u; (s < 16u) && (got + 48u <= RS_NFC_NDEF_MAX_BYTES); s++)
    {
        if (0u == (ndef_map & (1u << s)))
        {
            if (0u != got)
            {
                break;   /* NDEF area is contiguous */
            }

            continue;
        }

        uint8_t base = (uint8_t) (s * 4u);

        st = mfc_read_sector(base, 3u, &res->ndef_data[got], &g_key_data);

        if (RS_OK != st)
        {
            break;
        }

#if RS_NFC_BUILD_RAW_EXCHANGE
        if ((0u == got) && (48u == g_mfc.dump_len))
        {
            (void) memcpy(&g_mfc.dump[48], res->ndef_data, 16u);
            g_mfc.dump_blk = base;
            g_mfc.dump_len = 64u;
        }
#endif

        trailer = (uint8_t) (base + 3u);   /* sector we are authenticated to */
        got    += 48u;

        if (!have_mad)
        {
            res->data_area_size += 48u;
        }

        if (tlv_complete(res->ndef_data, got))
        {
            break;
        }

        if (!have_mad)
        {
            uint32_t z = 0u;

            while ((z < got) && (0u == res->ndef_data[z]))
            {
                z++;
            }

            if (z == got)
            {
                break;   /* empty, unformatted data area */
            }
        }
    }

    /* Trailer of the last NDEF sector read (read last: some access conditions
     * forbid it). Writeable = the data blocks may be written with key A, i.e.
     * access condition C1C2C3 = 000 for block 0 of the sector (true for the
     * transport configuration FF0780 and the NFC Forum read/write format
     * 7F0788; false for the read-only format 078F0F). The GPB byte is not used:
     * it is only meaningful on NFC Forum formatted cards. */
    if ((0u != trailer) && g_mfc.authed)
    {
        if (RS_OK == mfc_read_block(trailer, blk))
        {
            res->writeable = (0u == ((blk[7] & 0x10u) | (blk[8] & 0x11u)));
            g_wr_cache     = res->writeable ? 2u : 1u;
        }
        else
        {
            res->writeable = (2u == g_wr_cache);   /* trailer read failed: last known value */
        }
    }

#if RS_NFC_MFC_HALT_AFTER_READ
    /* HALT (encrypted while authenticated) so a card resting on the reader is
     * not re-discovered and re-read in a tight loop. No answer expected. */
    if (g_mfc.authed)
    {
        uint8_t  rx[MFC_FRAME_MAX];
        uint32_t rx_len  = 0u;
        uint32_t rx_bits = 0u;

        (void) mfc_send_cmd(MFC_CMD_HALT, 0u, rx, &rx_len, &rx_bits);
        g_mfc.authed = false;
    }
#endif

    (void) rs_nfc_ptx_bits_mode(false);

    /* A sector failed while the NDEF message was still incomplete: report a
     * read failure instead of handing a truncated message to the app. */
    if ((RS_ERR_READ_FAIL == st) && !tlv_complete(res->ndef_data, got))
    {
        return RS_ERR_READ_FAIL;
    }

    if (0u == got)
    {
        return (RS_OK == st) ? RS_ERR_NDEF_UNSUPPORTED : st;
    }

    return rs_ndef_parse_tlv_area(res->ndef_data, got, res, ndef_cap);
}

#if RS_NFC_BUILD_RAW_EXCHANGE
/* Diagnostic view for the "raw exchange" line: TX lists the READ commands,
 * RX the decrypted blocks 0,1,2 (UID/manufacturer + MAD) and, if read, the
 * first data block. */
rs_status_t rs_mfc_get_dump (uint8_t * tx, uint32_t * tx_len, uint8_t * rx, uint32_t * rx_len)
{
    if (!g_mfc.block0_valid || (*rx_len < g_mfc.dump_len))
    {
        *tx_len = 2u;   /* "30 00" already in tx */

        return RS_ERR_READ_FAIL;
    }

    static const uint8_t blk[4] = { 0u, 1u, 2u, 0u };
    uint8_t n = (uint8_t) (g_mfc.dump_len / 16u);

    for (uint8_t i = 0u; i < n; i++)
    {
        tx[2u * i]      = MFC_CMD_READ;
        tx[(2u * i) + 1u] = (3u == i) ? g_mfc.dump_blk : blk[i];
    }

    *tx_len = 2u * n;
    (void) memcpy(rx, g_mfc.dump, g_mfc.dump_len);
    *rx_len = g_mfc.dump_len;

    return RS_OK;
}
#endif /* RS_NFC_BUILD_RAW_EXCHANGE */

/***********************************************************************************************************************
 * Write / erase
 *
 * POC scope: only data blocks (block 0..2 of a sector, never block 0 of
 * sector 0, never a sector trailer) are written, so keys and access bits are
 * left untouched and every change can be undone. On a card without a MAD
 * (blank / transport configuration) a MAD1 that marks sectors 1..15 as NDEF
 * (AID 0x03E1) is written into blocks 1-2 first. The GPB / trailers are not
 * changed, so phones that require the full NFC Forum MIFARE Classic format
 * (MAD key A0A1A2A3A4A5, NDEF key D3F7D3F7D3F7) may still not see the message;
 * this firmware's reader does.
 **********************************************************************************************************************/
#define MFC_MAD_INFO       0x01u   /* MAD info byte (as written by NXP tools) */
#define MFC_WRITE_MAX      (2u + 248u + 1u)   /* TLV for RS_NFC_WRITE_MAX_BYTES */

/* MAD CRC-8 (AN10787): poly 0x1D, preset 0xC7, over bytes 1..31 of MAD1 */
static uint8_t mad_crc8 (const uint8_t * p, uint8_t n)
{
    uint8_t c = 0xC7u;

    for (uint8_t i = 0u; i < n; i++)
    {
        c ^= p[i];

        for (uint8_t b = 0u; b < 8u; b++)
        {
            c = (uint8_t) ((c & 0x80u) ? ((uint8_t) (c << 1) ^ 0x1Du) : (uint8_t) (c << 1));
        }
    }

    return c;
}

/* Receive a 4-bit (encrypted) ACK/NAK. */
static bool mfc_is_ack (rs_status_t st, const uint8_t * rx, uint32_t rx_len, uint32_t rx_bits)
{
    if ((RS_OK != st) || (1u != rx_len) || (4u != rx_bits))
    {
        return false;
    }

    uint8_t ks = 0u;

    for (uint8_t i = 0u; i < 4u; i++)
    {
        ks |= (uint8_t) (c1_bit(&g_mfc.cs, 0u, 0u) << i);
    }

    return MFC_ACK == ((rx[0] ^ ks) & 0x0Fu);
}

/* WRITE one 16-byte data block (two-step, both steps ACKed), then read it
 * back and compare. Any failure ends the session (tag drops to IDLE). */
static rs_status_t mfc_write_block (uint8_t block, const uint8_t data[16])
{
    uint8_t  rx[MFC_FRAME_MAX];
    uint32_t rx_len  = 0u;
    uint32_t rx_bits = 0u;

    if ((0u == block) || (3u == (block & 3u)))
    {
        return RS_ERR_INVALID_CFG;   /* manufacturer block / trailer: never */
    }

    rs_status_t st = mfc_send_cmd(MFC_CMD_WRITE, block, rx, &rx_len, &rx_bits);

    if (!mfc_is_ack(st, rx, rx_len, rx_bits))
    {
        g_mfc.authed = false;

        return (RS_OK == st) ? RS_ERR_CRED_INVALID : RS_ERR_INTERNAL;   /* NAK = no write permission */
    }

    uint8_t plain[18];
    uint8_t tx[18];
    uint8_t par[18];

    (void) memcpy(plain, data, 16u);
    crc_a_append(plain, 16u);
    mfc_encrypt(plain, tx, par, 18u, 0u);

    st = mfc_xchg(tx, par, 18u, rx, &rx_len, &rx_bits);

    if (!mfc_is_ack(st, rx, rx_len, rx_bits))
    {
        g_mfc.authed = false;

        return RS_ERR_INTERNAL;
    }

    uint8_t chk[16];

    st = mfc_read_block(block, chk);

    if (RS_OK != st)
    {
        return st;
    }

    return (0 == memcmp(chk, data, 16u)) ? RS_OK : RS_ERR_INTERNAL;
}

rs_status_t rs_mfc_write_ndef (const uint8_t * ndef, uint16_t ndef_len)
{
    uint8_t     area[MFC_WRITE_MAX + 15u];
    uint16_t    n  = 0u;
    rs_status_t st = RS_OK;

    if ((NULL != ndef) && ((ndef_len == 0u) || (ndef_len > 248u)))
    {
        return RS_ERR_INVALID_CFG;
    }

    if (!g_mfc.authed)
    {
        return RS_ERR_READ_FAIL;   /* no Crypto1 session left from the read pass */
    }

    if ((NULL == ndef) && !g_mfc.have_mad)
    {
        return RS_OK;              /* erase on a card without NDEF area: nothing to do */
    }

    /* NDEF Message TLV + Terminator, zero padded to whole blocks */
    area[n++] = 0x03u;
    area[n++] = (NULL != ndef) ? (uint8_t) ndef_len : 0u;

    if (NULL != ndef)
    {
        (void) memcpy(&area[n], ndef, ndef_len);
        n = (uint16_t) (n + ndef_len);
    }

    area[n++] = 0xFEu;

    uint16_t blocks = (uint16_t) ((n + 15u) / 16u);

    (void) memset(&area[n], 0, (size_t) (blocks * 16u) - n);

    if (RS_OK != rs_nfc_ptx_bits_mode(true))
    {
        return RS_ERR_INTERNAL;
    }

    /* ---- blank card: create MAD1 in sector 0 (blocks 1-2) ---- */
    if (!g_mfc.have_mad)
    {
        uint8_t mad[32];

        mad[1] = MFC_MAD_INFO;

        for (uint8_t i = 2u; i < 32u; i += 2u)
        {
            mad[i]      = 0x03u;   /* AID 0x03E1, stored as 03 E1 */
            mad[i + 1u] = 0xE1u;
        }

        mad[0] = mad_crc8(&mad[1], 31u);

        st = mfc_auth(0u, g_mfc_keys[g_key_sector0]);

        if (RS_OK == st)
        {
            st = mfc_write_block(1u, &mad[0]);
        }

        if (RS_OK == st)
        {
            st = mfc_write_block(2u, &mad[16]);
        }

        if (RS_OK == st)
        {
            g_mfc.have_mad = true;
            g_mfc.ndef_map = 0xFFFEu;
        }

        RS_LOG("MFC write MAD: st=%d", (int) st);
    }

    /* ---- NDEF data blocks, in MAD order, skipping trailers ---- */
    uint16_t done = 0u;

    for (uint8_t s = 1u; (RS_OK == st) && (s < 16u) && (done < blocks); s++)
    {
        if (0u == (g_mfc.ndef_map & (1u << s)))
        {
            continue;
        }

        uint8_t base = (uint8_t) (s * 4u);

        st = mfc_auth(base, g_mfc_keys[g_key_data]);

        for (uint8_t b = 0u; (RS_OK == st) && (b < 3u) && (done < blocks); b++)
        {
            st = mfc_write_block((uint8_t) (base + b), &area[16u * done]);
            done++;
        }

        if (RS_OK != st)
        {
            RS_LOG("MFC write sec %u: st=%d", (unsigned) s, (int) st);
        }
    }

    if ((RS_OK == st) && (done < blocks))
    {
        st = RS_ERR_BUFFER_OVERFLOW;   /* not enough NDEF sectors */
    }

    (void) rs_nfc_ptx_bits_mode(false);

    return st;
}

#endif /* RS_NFC_MFC_ENABLE */
