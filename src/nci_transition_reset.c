/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 * Copyright (C) 2019-2024 Slava Monich <slava@monich.com>
 * Copyright (C) 2019-2021 Jolla Ltd.
 *
 * You may use this file under the terms of the BSD license as follows:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  1. Redistributions of source code must retain the above copyright
 *     notice, this list of conditions and the following disclaimer.
 *
 *  2. Redistributions in binary form must reproduce the above copyright
 *     notice, this list of conditions and the following disclaimer
 *     in the documentation and/or other materials provided with the
 *     distribution.
 *
 *  3. Neither the names of the copyright holders nor the names of its
 *     contributors may be used to endorse or promote products derived
 *     from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 * The views and conclusions contained in the software and documentation
 * are those of the authors and should not be interpreted as representing
 * any official policies, either expressed or implied.
 */

#include "nci_transition_impl.h"
#include "nci_util_p.h"
#include "nci_sar.h"
#include "nci_sm.h"
#include "nci_log.h"

typedef NciTransitionClass NciTransitionResetClass;
typedef struct nci_transition_reset {
    NciTransition transition;
    guint run_id;
} NciTransitionReset;

#define THIS_TYPE nci_transition_reset_get_type()
#define THIS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, THIS_TYPE, NciTransitionReset)
#define PARENT_CLASS (nci_transition_reset_parent_class)
#define PARENT_CLASS_CALL(method) (NCI_TRANSITION_CLASS(PARENT_CLASS)->method)

GType THIS_TYPE NCI_INTERNAL;
G_DEFINE_TYPE(NciTransitionReset, nci_transition_reset, NCI_TYPE_TRANSITION)

/*
 * The reset sequence goes like this:
 *
 *            +-----------+                             +=========+
 *            | RESET_CMD |----- error ---------------->| Failure |
 *            +-----------+                             +=========+
 *                  |                                        ^
 *                  ok                                       |
 *                  |                                        |
 *                  v                                        |
 *       +-----------------------+                           |
 *       | Determine NCI version |---- unexpected ---------->+
 *       +-----------------------+                           |
 *            |              |                               |
 *            v1             v2                              |
 *            |              |                               |
 *            |         +-------------------------+          |
 *            |         | Wait for CORE_RESET_NTF |          |
 *            v         +-------------------------+          |
 *     +-------------+              |                        |
 *     | INIT_CMD v1 |-- error -----|----------------------->+
 *     +-------------+              v                        |
 *            |          +------------------------+          |
 *            ok         | CORE_RESET_NTF arrives |          |
 *            |          +------------------------+          |
 *            |                     |                        |
 *            |                     v                        |
 *            |              +-------------+                 |
 *            |              | INIT_CMD v2 |-- error ------->/
 *            |              +-------------+
 *            |                     |
 *            |                     ok
 *            |                     |
 *            v                     v
 *          +-------------------------+
 *          |     coreInitialized()   |
 *          +-------------------------+
 *                       |
 *                    [resume]
 *                       |
 *                       v
 *          +-------------------------+
 *          |      SET_CONFIG_CMD     |
 *          +-------------------------+
 *                       |
 *                       v
 *                  +=========+
 *                  | Success |
 *                  +=========+
 */

#define DEFAULT_TOTAL_DURATION (500) /* ms */

enum llcp_param {
    LLCP_PARAM_VERSION = 1,
    LLCP_PARAM_MIUX = 2,
    LLCP_PARAM_WKS = 3,
    LLCP_PARAM_LTO = 4,
    LLCP_PARAM_RW = 5,
    LLCP_PARAM_SN = 6,
    LLCP_PARAM_OPT = 7,
    LLCP_PARAM_SDREQ = 8,    /* LLCP 1.1 */
    LLCP_PARAM_SDRES = 9     /* LLCP 1.1 */
};

static const guint8 NFC_DEP_LLCP_MAGIC[] = { 0x46, 0x66, 0x6d };
static const guint8 NFC_DEP_PARAM_MIUX[] = {
    LLCP_PARAM_MIUX, 0x02, 0x07, 0xff   /* 0x7ff + 128 = 2175 bytes */
};
static const guint8 NFC_DEP_PARAM_LTO[] = {
    LLCP_PARAM_LTO, 0x01, 0x64          /* LTO: 1000 ms */
};
static const guint8 NFC_DEP_PARAM_OPT[] = {
    LLCP_PARAM_OPT, 0x01, 0x03          /* OPT: CO+CL */
};

#define ARRAY_AND_SIZE(a) a, sizeof(a)

/*==========================================================================*
 * Implementation
 *==========================================================================*/

static
void
nci_transition_reset_set_config_rsp(
    NCI_REQUEST_STATUS status,
    const GUtilData* payload,
    NciTransition* self)
{
    NciSm* sm = nci_transition_sm(self);

    if (status == NCI_REQUEST_CANCELLED || !nci_transition_active(self)) {
        GDEBUG("CORE_SET_CONFIG cancelled");
        return;
    } else if (status == NCI_REQUEST_TIMEOUT) {
        GDEBUG("CORE_SET_CONFIG timed out");
    } else if (sm) {
        /*
         * [NFCForum-TS-NCI-1.0]
         * Table 10: Control Messages for Setting Configuration Parameters
         *
         * CORE_SET_CONFIG_RSP
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Status                                  |
         * | 1      | 1    | The number of invalid Parameters (n)    |
         * | 2      | n    | Invalid parameters                      |
         * +=========================================================+
         */
        if (status == NCI_REQUEST_SUCCESS &&
            payload->size >= 2 &&
            payload->bytes[0] == NCI_STATUS_OK) {
            GDEBUG("%c CORE_SET_CONFIG_RSP ok", DIR_IN);
        } else {
            GWARN("CORE_SET_CONFIG_CMD failed (continuing anyway)");
        }
        nci_transition_finish(self, NULL);
        return;
    }
    nci_sm_error(sm);
}

static
void
nci_transition_reset_set_config(
    NciTransition* self)
{
    /*
     * [NFCForum-TS-NCI-1.0]
     * Table 10: Control Messages for Setting Configuration Parameters
     *
     * CORE_SET_CONFIG_CMD
     *
     * +=========================================================+
     * | Offset | Size | Description                             |
     * +=========================================================+
     * | 0      | 1    | The number of Parameter fields (n)      |
     * | 1      | ...  | Parameters * n                          |
     * |        |      +-----------------------------------------+
     * |        |      | ID  | 1 | The identifier                |
     * |        |      | Len | 1 | The length of Val (m)         |
     * |        |      | Val | m | The value of the parameter    |
     * +=========================================================+
     */
    static const guint8 cmd_prefix[] = {
        7, /* Includes LN_ATR_RES_GEN_BYTES and PN_ATR_REQ_GEN_BYTES */
        NCI_CONFIG_TOTAL_DURATION, 0x02,
        (guint8)(DEFAULT_TOTAL_DURATION & 0xff),
        (guint8)((DEFAULT_TOTAL_DURATION >> 8) & 0xff),
        NCI_CONFIG_PA_BAIL_OUT, 0x01, 0x00,
        NCI_CONFIG_PB_BAIL_OUT, 0x01, 0x00,
        NCI_CONFIG_LN_ATR_RES_CONFIG, 0x01, 0x30,
        NCI_CONFIG_PN_ATR_REQ_CONFIG, 0x01, 0x30
    };

    NciSm* sm = nci_transition_sm(self);
    GByteArray* gb = g_byte_array_sized_new(20);
    GByteArray* cmd = g_byte_array_sized_new(61);
    GBytes* cmd_bytes;
    guint8 tlv[4];

    /* Build ATR_REQ/ATR_RES General Bytes (LLCP Magic + TLVs) */
    g_byte_array_append(gb, ARRAY_AND_SIZE(NFC_DEP_LLCP_MAGIC));
    tlv[0] = LLCP_PARAM_VERSION;
    tlv[1] = 1;
    tlv[2] = sm->llc_version;
    g_byte_array_append(gb, tlv, 3);
    g_byte_array_append(gb, ARRAY_AND_SIZE(NFC_DEP_PARAM_MIUX));
    tlv[0] = LLCP_PARAM_WKS;
    tlv[1] = 2;
    tlv[2] = (guint8)(sm->llc_wks >> 8);
    tlv[3] = (guint8)(sm->llc_wks);
    g_byte_array_append(gb, tlv, 4);
    g_byte_array_append(gb, ARRAY_AND_SIZE(NFC_DEP_PARAM_LTO));
    g_byte_array_append(gb, ARRAY_AND_SIZE(NFC_DEP_PARAM_OPT));

    /* Append LN_ATR_RES_GEN_BYTES and PN_ATR_REQ_GEN_BYTES to the template */
    g_byte_array_append(cmd, ARRAY_AND_SIZE(cmd_prefix));
    tlv[0] = NCI_CONFIG_LN_ATR_RES_GEN_BYTES;
    tlv[1] = (guint8)gb->len;
    g_byte_array_append(cmd, tlv, 2); /* Only type and length */
    g_byte_array_append(cmd, gb->data, gb->len);
    tlv[0] = NCI_CONFIG_PN_ATR_REQ_GEN_BYTES;
    g_byte_array_append(cmd, tlv, 2); /* Same length */
    g_byte_array_append(cmd, gb->data, gb->len);

    g_byte_array_free(gb, TRUE);
    cmd_bytes = g_byte_array_free_to_bytes(cmd);
    GDEBUG("%c CORE_SET_CONFIG_CMD", DIR_OUT);
    nci_transition_send_command(self,
        NCI_GID_CORE, NCI_OID_CORE_SET_CONFIG, cmd_bytes,
        nci_transition_reset_set_config_rsp);
    g_bytes_unref(cmd_bytes);
}

static
void
nci_transition_reset_init_done(
    NciTransition* self,
    const GUtilData* payload)
{
    /*
     * The handler of the signal emitted by nci_sm_initialized() may restart
     * this transition, which increments its (i.e. our) run id. If we detect
     * the run id change, we must abort the initialization sequence.
     */
    const guint run_id = THIS(self)->run_id;

    /*
     * Android's HIDL-based HAL expects CORE_INIT_RSP that includes the
     * redundant 3-byte NCI packet header, prepend it to the payload.
     */
    guchar* nci_packet = g_malloc(payload->size + 3);
    GBytes* bytes;

    memcpy(nci_packet + 3, payload->bytes, payload->size);
    nci_packet[0] = NCI_MT_RSP_PKT | NCI_GID_CORE;
    nci_packet[1] = NCI_OID_CORE_INIT;
    nci_packet[2] = (guchar) payload->size;
    bytes = g_bytes_new_take(nci_packet, payload->size + 3);
    nci_sm_initialized(nci_transition_sm(self), bytes);
    g_bytes_unref(bytes);

    /*
     * coreInitialized() hook could pause this transition or even restart
     * the whole state machine (and re-run this reset transition).
     */
    if (run_id == THIS(self)->run_id /* the transtion wasn't restarted */ &&
        !self->paused && nci_transition_active(self)) {
        nci_transition_reset_set_config(self);
    }
}

static
void
nci_transition_reset_init_v1_rsp(
    NCI_REQUEST_STATUS status,
    const GUtilData* payload,
    NciTransition* self)
{
    NciSm* sm = nci_transition_sm(self);
    NciSar* sar = nci_sm_sar(sm);

    if (status == NCI_REQUEST_CANCELLED || !nci_transition_active(self)) {
        GDEBUG("%c CORE_INIT (v1) cancelled", DIR_IN);
    } else if (status == NCI_REQUEST_TIMEOUT) {
        GDEBUG("%c CORE_INIT (v1) timed out", DIR_IN);
        nci_sm_error(sm);
    } else if (sar && status == NCI_REQUEST_SUCCESS) {
        const guint8* pkt = payload->bytes;
        const guint len = payload->size;
        guint n; /* Number of Supported RF Interfaces */

        /*
         * [NFCForum-TS-NCI-1.0]
         * Table 8: Control Messages to Initialize the NFCC
         *
         * CORE_INIT_RSP
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Status                                  |
         * | 1      | 4    | NFCC Features                           |
         * | 5      | 1    | Number of Supported RF Interfaces (n)   |
         * | 6      | n    | Supported RF Interfaces                 |
         * | 6 + n  | 1    | Max Logical Connections                 |
         * | 7 + n  | 2    | Max Routing Table Size                  |
         * | 9 + n  | 1    | Max Control Packet Payload Size         |
         * | 10 + n | 2    | Max Size for Large Parameters           |
         * | 12 + n | 1    | Manufacturer ID                         |
         * | 13 + n | 4    | Manufacturer Specific Information       |
         * +=========================================================+
         */
        if (len >= 17 && pkt[0] == NCI_STATUS_OK &&
            len == ((n = pkt[5]) + 17)) {
            const guint8* rf_interfaces = pkt + 6;
            guint8 max_logical_conns = pkt[6 + n];
            guint8 max_control_payload = pkt[9 + n];

            if (sm->rf_interfaces) {
                g_bytes_unref(sm->rf_interfaces);
                sm->rf_interfaces = NULL;
            }
            if (n > 0) {
                sm->rf_interfaces = g_bytes_new(rf_interfaces, n);
            }

            sm->nfcc_discovery = pkt[1];
            sm->nfcc_routing = pkt[2];
            sm->nfcc_power = pkt[3];
            sm->max_routing_table_size = ((guint)pkt[8 + n] << 8) + pkt[7 + n];

            GDEBUG("%c CORE_INIT_RSP (v1) ok", DIR_IN);
            GDEBUG("  Features = %02x %02x %02x %02x",
                pkt[1], pkt[2], pkt[3], pkt[4]);
#if GUTIL_LOG_DEBUG
            if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                GString* buf = g_string_new(NULL);
                guint i;

                for (i = 0; i < n; i++) {
                    g_string_append_printf(buf, " %02x", rf_interfaces[i]);
                }
                GDEBUG("  Supported interfaces =%s", buf->str);
                g_string_free(buf, TRUE);
            }
#endif
            GDEBUG("  Max Logical Connections = %u", max_logical_conns);
            GDEBUG("  Max Routing Table Size = %u", sm->max_routing_table_size);
            GDEBUG("  Max Control Packet Size = %u", max_control_payload);
            GDEBUG("  Manufacturer = 0x%02x", pkt[12 + n]);
            GDEBUG("  Manufacturer Info = %02x %02x %02x %02x",
                pkt[13 + n], pkt[14 + n], pkt[15 + n], pkt[16 + n]);

            nci_sar_set_max_logical_connections(sar, max_logical_conns);
            nci_sar_set_max_control_payload_size(sar, max_control_payload);
            nci_sar_set_max_data_payload_size(sar, 0 /* Reset to default */);
            nci_transition_reset_init_done(self, payload);
            return;
        }
        GWARN("CORE_INIT (v1) failed (or is incomprehensible)");
        nci_sm_error(sm);
    }
}

static
void
nci_transition_reset_init_v2_rsp(
    NCI_REQUEST_STATUS status,
    const GUtilData* payload,
    NciTransition* self)
{
    NciSm* sm = nci_transition_sm(self);
    NciSar* sar = nci_sm_sar(sm);

    if (status == NCI_REQUEST_CANCELLED || !nci_transition_active(self)) {
        GDEBUG("CORE_INIT (v2) cancelled");
        return;
    } else if (status == NCI_REQUEST_TIMEOUT) {
        GDEBUG("CORE_INIT (v2) timed out");
    } else if (sar && status == NCI_REQUEST_SUCCESS) {
        const guint8* pkt = payload->bytes;
        const guint len = payload->size;
        guint n; /* Number of Supported RF Interfaces */

        /*
         * NFC Controller Interface (NCI), Version 2.0, Section 4.2
         *
         * CORE_INIT_RSP
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Status                                  |
         * | 1      | 4    | NFCC Features                           |
         * | 5      | 1    | Max Logical Connections                 |
         * | 6      | 2    | Max Routing Table Size                  |
         * | 8      | 1    | Max Control Packet Payload Size         |
         * | 9      | 1    | Max Static HCI Packet Size              |
         * | 10     | 1    | Number of Static HCI Connection Credits |
         * | 11     | 2    | Max NFC-V RF Frame Size                 |
         * | 13     | 1    | Number of Supported RF Interfaces (n)   |
         * | 14     | ...  | Supported RF Interfaces and Extensions  |
         * |        |      +-----------------------------------------+
         * |        |      | Interface  | 1 | RF Interfaces          |
         * |        |      | Ext Count  | 1 | Number of exts (x)     |
         * |        |      | Extensions | x | Supported extensions   |
         * +=========================================================+
         */
        if (len >= 14 && pkt[0] == NCI_STATUS_OK &&
            len >= (2 * (n = pkt[13]) + 14)) {
            guint8 max_logical_conns = pkt[5];
            guint8 max_control_payload = pkt[8];
            guint i;

            if (sm->rf_interfaces) {
                g_bytes_unref(sm->rf_interfaces);
                sm->rf_interfaces = NULL;
            }

            if (n > 0) {
                const guint8* ptr = pkt + 14;
                const guint8* end = pkt + len;
                GByteArray* ifs = g_byte_array_sized_new(n/2);

                /* Respect both interface count and packet boundaries */
                for (i = 0;
                     i < n && (ptr + 1) < end && ptr + 2 + ptr[1] <= end;
                     i++, ptr += 2 + ptr[1]) {
                    g_byte_array_append(ifs, ptr, 1);
                }
                sm->rf_interfaces = g_byte_array_free_to_bytes(ifs);
            }

            sm->nfcc_discovery = pkt[1];
            sm->nfcc_routing = pkt[2];
            sm->nfcc_power = pkt[3];
            sm->max_routing_table_size = ((guint)pkt[7] << 8) + pkt[6];

            GDEBUG("%c CORE_INIT_RSP (v2) ok", DIR_IN);
            GDEBUG("  Features = %02x %02x %02x %02x",
                pkt[1], pkt[2], pkt[3], pkt[4]);
#if GUTIL_LOG_DEBUG
            if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                GString* buf = g_string_new(NULL);

                if (sm->rf_interfaces) {
                    gsize k;
                    const guint8* ifs = g_bytes_get_data(sm->rf_interfaces, &k);

                    for (i = 0; i < k; i++) {
                        g_string_append_printf(buf, " %02x", ifs[i]);
                    }
                }
                GDEBUG("  Supported interfaces =%s", buf->str);
                g_string_free(buf, TRUE);
            }
#endif
            GDEBUG("  Max Logical Connections = %u", max_logical_conns);
            GDEBUG("  Max Routing Table Size = %u", sm->max_routing_table_size);
            GDEBUG("  Max Control Packet Size = %u", max_control_payload);

            nci_sar_set_max_logical_connections(sar, max_logical_conns);
            nci_sar_set_max_control_payload_size(sar, max_control_payload);
            nci_sar_set_max_data_payload_size(sar, 0 /* Reset to default */);
            nci_transition_reset_init_done(self, payload);
            return;
        }
        GWARN("CORE_INIT (v2) failed (or is incomprehensible)");
    }
    nci_sm_error(sm);
}

static
void
nci_transition_reset_rsp(
    NCI_REQUEST_STATUS status,
    const GUtilData* payload,
    NciTransition* self)
{
    NciSm* sm = nci_transition_sm(self);

    if (status == NCI_REQUEST_CANCELLED || !nci_transition_active(self)) {
        GDEBUG("CORE_RESET cancelled");
        return;
    } else if (status == NCI_REQUEST_TIMEOUT) {
        GDEBUG("CORE_RESET timed out");
    } else if (sm && status == NCI_REQUEST_SUCCESS) {
        const guint8* pkt = payload->bytes;
        const guint len = payload->size;

        /*
         * [NFCForum-TS-NCI-1.0]
         * Table 5: Control Messages to Reset the NFCC
         *
         * CORE_RESET_RSP
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Status                                  |
         * | 1      | 1    | NCI Version (0x10 == 1.0)               |
         * | 2      | 1    | Configuration Status                    |
         * +=========================================================+
         */
        if (len == 3) {
            if (pkt[0] == NCI_STATUS_OK) {
                sm->version = pkt[1];
                GDEBUG("%c CORE_RESET_RSP (v1) ok", DIR_IN);
                GDEBUG("  NCI Version = %u.%u", pkt[1] >> 4, pkt[1] & 0x0f);
                GDEBUG("  Configuration Status = %u", pkt[2]);
                GDEBUG("%c CORE_INIT_CMD (v1)", DIR_OUT);
                nci_transition_send_command(self, NCI_GID_CORE,
                    NCI_OID_CORE_INIT, NULL, nci_transition_reset_init_v1_rsp);
                return;
            }
            GWARN("CORE_RESET_CMD failed");
        } else if (len == 1) {
            if (pkt[0] == NCI_STATUS_OK) {
                /* Wait for notification */
                GDEBUG("%c CORE_RESET_RSP (v2) ok", DIR_IN);
                return;
            }
            GWARN("CORE_RESET_CMD (v2) failed");
        } else {
            GWARN("Unexpected CORE_RESET_RSP length %u byte(s)", len);
        }
    }
    nci_sm_error(sm);
}

/*==========================================================================*
 * Interface
 *==========================================================================*/

NciTransition*
nci_transition_reset_new(
    NciSm* sm)
{
    NciState* dest = nci_sm_get_state(sm, NCI_RFST_IDLE);

    if (dest) {
        NciTransition* self = g_object_new(THIS_TYPE, NULL);

        nci_transition_init_base(self, sm, dest);
        return self;
    }
    return NULL;
}

/*==========================================================================*
 * Methods
 *==========================================================================*/

static
void
nci_transition_reset_handle_ntf(
    NciTransition* self,
    guint8 gid,
    guint8 oid,
    const GUtilData* payload)
{
    NciSm* sm = nci_transition_sm(self);

    switch (gid) {
    case NCI_GID_CORE:
        switch (oid) {
        case NCI_OID_CORE_RESET:
            /* Notification is only expected in NCI 2.x case */
            if (sm) {
                const guint8* pkt = payload->bytes;
                const guint len = payload->size;

                if (len >= 5 && (5 + pkt[4]) <= len) {
                    /* Disable all post NCI 2.0 features: */
                    static const guint8 cmd[] = { 0x00, 0x00 };

                    /*
                     * NFC Controller Interface (NCI), Version 2.0
                     * Section 4.1
                     *
                     * CORE_RESET_NTF
                     *
                     * +=====================================================+
                     * | Offset | Size | Description                         |
                     * +=====================================================+
                     * | 0      | 1    | Reset Trigger                       |
                     * | 1      | 1    | Configuration Status                |
                     * | 2      | 1    | NCI Version (0x20 == 2.0)           |
                     * | 3      | 1    | Manufacturer ID                     |
                     * | 4      | 1    | Manufacturer Info Length (n)        |
                     * | 5      | n    | Manufacturer Info                   |
                     * +=====================================================+
                     */
                    sm->version = pkt[2];
                    GDEBUG("CORE_RESET_NTF (v2)");
                    GDEBUG("  Reset Trigger = %u", pkt[0]);
                    GDEBUG("  Configuration Status = %u", pkt[1]);
                    GDEBUG("  NCI Version = %u.%u", pkt[2] >> 4, pkt[2] & 0x0f);
                    GDEBUG("  Manufacturer = 0x%02x", pkt[3]);
#if GUTIL_LOG_DEBUG
                    if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                        GString* buf = g_string_new(NULL);
                        guint i;

                        for (i = 0; i < pkt[4]; i++) {
                            g_string_append_printf(buf, " %02x", pkt[5 + i]);
                        }
                        GDEBUG("  Manufacturer Info =%s", buf->str);
                        g_string_free(buf, TRUE);
                    }
#endif
                    GDEBUG("%c CORE_INIT_CMD (v2)", DIR_OUT);
                    nci_transition_send_command_static(self,
                        NCI_GID_CORE, NCI_OID_CORE_INIT, cmd, sizeof(cmd),
                        nci_transition_reset_init_v2_rsp);
                    return;
                }
            }
        }
        break;
    }
    PARENT_CLASS_CALL(handle_ntf)(self, gid, oid, payload);
}

static
gboolean
nci_transition_reset_start(
    NciTransition* self)
{
    NciSm* sm = nci_transition_sm(self);

    if (sm && PARENT_CLASS_CALL(start)(self)) {
        /*
         * [NFCForum-TS-NCI-1.0]
         * Table 5: Control Messages to Reset the NFCC
         *
         * CORE_RESET_CMD
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Reset Type  | 0 | Keep Configuration    |
         * |        |      |             | 1 | Reset Configuration   |
         * +=========================================================+
         */
        static const guint8 cmd[] = { 0x00 /* Keep Configuration */ };

        /* New id for the next run */
        THIS(self)->run_id++;

        /* Reset the state */
        if (sm->rf_interfaces) {
            g_bytes_unref(sm->rf_interfaces);
            sm->rf_interfaces = NULL;
        }
        sm->max_routing_table_size = 0;
        sm->nfcc_discovery = NCI_NFCC_DISCOVERY_NONE;
        sm->nfcc_routing = NCI_NFCC_ROUTING_NONE;
        sm->nfcc_power = NCI_NFCC_POWER_NONE;

        GDEBUG("%c CORE_RESET_CMD", DIR_OUT);
        return nci_transition_send_command_static(self,
            NCI_GID_CORE, NCI_OID_CORE_RESET, cmd, sizeof(cmd),
            nci_transition_reset_rsp);
    }
    return FALSE;
}

static
void
nci_transition_reset_resume(
    NciTransition* self)
{
    /* We can only be paused right before sending SET_CONFIG_CMD */
    PARENT_CLASS_CALL(resume)(self);
    nci_transition_reset_set_config(self);
}

/*==========================================================================*
 * Internals
 *==========================================================================*/

static
void
nci_transition_reset_init(
    NciTransitionReset* self)
{
}

static
void
nci_transition_reset_class_init(
    NciTransitionResetClass* klass)
{
    klass->name = "Reset";
    klass->start = nci_transition_reset_start;
    klass->resume = nci_transition_reset_resume;
    klass->handle_ntf = nci_transition_reset_handle_ntf;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
