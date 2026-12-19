/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 * Copyright (C) 2019-2025 Slava Monich <slava@monich.com>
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

#include "nci_sm.h"
#include "nci_sar.h"
#include "nci_param.h"
#include "nci_state.h"
#include "nci_transition.h"
#include "nci_util_p.h"
#include "nci_log.h"

#include <gutil_macros.h>
#include <gutil_misc.h>
#include <gutil_weakref.h>

#include <glib-object.h>

typedef GObjectClass NciSmObjectClass;

typedef struct nci_sm_object {
    GObject object;
    NciSm sm;
    GUtilWeakRef* ref;
    GPtrArray* states;
    GPtrArray* transitions;
    NciTransition* reset_transition;
    NciTransition* next_transition;
    NciTransition* active_transition;
    NciState* active_state;
    NciCorePause* pause;
    guint transition_id;
    gint entering_state;
    guint pending_switch_id;
    guint32 pending_signals;
    NciNfcid1 default_la_nfcid1;
    NciAtsHb default_li_a_hb;
} NciSmObject;

struct nci_core_pause {
    gint ref_count;
    GUtilWeakRef* sm_ref;
};

typedef struct nci_sm_closure {
    GCClosure cclosure;
    gpointer* user_data;
    union {
        GCallback cb;
        NciSmFunc state;
        NciSmIntfActivationFunc intf_activation;
        NciSmInitializedFunc initialized;
        NciSmPreDiscoverFunc prediscover;
    } func;
} NciSmClosure;

typedef struct nci_sm_switch {
    NciSmObject* obj;
    NciState* state;
} NciSmSwitch;

G_DEFINE_TYPE(NciSmObject, nci_sm_object, G_TYPE_OBJECT)

#define PARENT_CLASS nci_sm_object_parent_class
#define THIS_TYPE nci_sm_object_get_type()
#define THIS(obj) G_TYPE_CHECK_INSTANCE_CAST(obj, THIS_TYPE, NciSmObject)

typedef enum nci_sm_signal {
    SIGNAL_BUSY, /* Must be emitted before next/last state */
    SIGNAL_NEXT_STATE,
    SIGNAL_LAST_STATE,
    SIGNAL_INTF_ACTIVATED,
    SIGNAL_INITIALIZED,
    SIGNAL_PREDISCOVER,
    SIGNAL_COUNT
} NCI_SM_SIGNAL;

#define SIGNAL_BUSY_NAME            "nci-sm-busy"
#define SIGNAL_LAST_STATE_NAME      "nci-sm-last-state"
#define SIGNAL_NEXT_STATE_NAME      "nci-sm-next-state"
#define SIGNAL_INTF_ACTIVATED_NAME  "nci-sm-intf-activated"
#define SIGNAL_INITIALIZED_NAME     "nci-sm-initialized"
#define SIGNAL_PREDISCOVER_NAME     "nci-sm-prediscover"

static guint nci_sm_signals[SIGNAL_COUNT] = { 0 };

#define NCI_IS_INTERNAL_STATE(state) ((state) < NCI_RFST_IDLE)

#define NCI_TECH_DEFAULT (NCI_TECH_A|NCI_TECH_B|NCI_TECH_F)

/* Config file name is extern for unit tests */
const char* nci_sm_config_file = "/etc/libncicore.conf";
static const char CONFIG_SECTION[] = "Configuration";
static const char CONFIG_LIST_SEPARATORS[] = ";,";
static const char CONFIG_ENTRY_LA_NFCID1[] = "LA_NFCID1";
static const char CONFIG_ENTRY_LI_A_HB[] = "LI_A_HB";
static const char CONFIG_ENTRY_TECHNOLOGIES[] = "Technologies";
static const char CONFIG_TECH_TYPE_A[] = "A";
static const char CONFIG_TECH_TYPE_B[] = "B";
static const char CONFIG_TECH_TYPE_F[] = "F";
static const char CONFIG_TECH_TYPE_V[] = "V";
static const char CONFIG_TECH_POLL_A[] = "Poll-A";
static const char CONFIG_TECH_POLL_B[] = "Poll-B";
static const char CONFIG_TECH_POLL_F[] = "Poll-F";
static const char CONFIG_TECH_POLL_V[] = "Poll-V";
static const char CONFIG_TECH_LISTEN_A[] = "Listen-A";
static const char CONFIG_TECH_LISTEN_B[] = "Listen-B";
static const char CONFIG_TECH_LISTEN_F[] = "Listen-F";
static const char CONFIG_TECH_LISTEN_V[] = "Listen-V";

typedef struct nci_tech_option {
    const char* name;
    NCI_TECH tech;
} NciTechOption;

static inline NciSmObject* nci_sm_object_cast(NciSm* sm) /* NULL safe */
    { return G_LIKELY(sm) ? THIS(G_CAST(sm, NciSmObject, sm)) : NULL; }

/*==========================================================================*
 * Implementation
 *==========================================================================*/

static
inline
void
nci_sm_queue_signal(
    NciSmObject* self,
    NCI_SM_SIGNAL sig)
{
    self->pending_signals |= (1 << sig);
}

static
void
nci_sm_emit_pending_signals(
    NciSmObject* self)
{
    if (self->pending_signals) {
        GObject* obj = &self->object;
        int sig;

        /* Handlers could drops their references to us */
        g_object_ref(obj);
        for (sig = 0; self->pending_signals && sig < SIGNAL_COUNT; sig++) {
            const guint32 signal_bit = (1 << sig);
            if (self->pending_signals & signal_bit) {
                self->pending_signals &= ~signal_bit;
                g_signal_emit(obj, nci_sm_signals[sig], 0);
            }
        }
        /* And release the temporary reference */
        g_object_unref(obj);
    }
}

static
NciState*
nci_sm_add_new_state(
    NciSm* sm,
    NciState* (*fn)(NciSm* sm))
{
    NciState* state = fn(sm);

    nci_sm_add_state(sm, state);
    nci_state_unref(state);
    return state;
}

static
void
nci_sm_add_new_transition(
    NciSm* sm,
    NCI_STATE state,
    NciTransition* (*fn)(NciSm* sm))
{
    NciTransition* transition = fn(sm);

    nci_sm_add_transition(sm, state, transition);
    nci_transition_unref(transition);
}

static
void
nci_sm_weak_pointer_notify(
   gpointer data,
   GObject* dead_object)
{
    NciSm** ptr = data;
    NciSmObject* dead_self = G_CAST(dead_object, NciSmObject, object);

    if (*ptr == &dead_self->sm) {
        *ptr = NULL;
    }
}

static
void
nci_sm_finish_active_transition(
    NciSmObject* self)
{
    if (self->active_transition) {
        NciTransition* finished = self->active_transition;

        self->pause = NULL;
        self->active_transition = NULL;
        nci_transition_finished(finished);
        nci_transition_unref(finished);
    }
}

static
gboolean
nci_sm_start_transition(
    NciSmObject* self,
    NciTransition* transition)
{
    /* Caller checks that transition is not NULL */
    if (self->active_transition != transition) {
        nci_sm_finish_active_transition(self);
    }

    /* Dismiss the pause if there was one */
    self->pause = NULL;

    /* Optimistically mark this transition as active */
    self->active_transition = nci_transition_ref(transition);
    if (nci_transition_start(transition)) {
        /* Transition has started, deactivate the state */
        self->transition_id++;
        if (self->active_state) {
            nci_state_leave(self->active_state);
            self->active_state = NULL;
        }
        return TRUE;
    } else if (self->active_transition == transition) {
        /* Ne need to finish it because it hasn't been started */
        nci_transition_unref(self->active_transition);
        self->active_transition = NULL;
    }
    return FALSE;
}

static
void
nci_sm_set_last_state(
    NciSmObject* self,
    NciState* state)
{
    NciSm* sm = &self->sm;

    if (sm->last_state != state && state) {
        GDEBUG("Current state %s -> %s", sm->last_state->name, state->name);
        sm->last_state = state;
        nci_sm_queue_signal(self, SIGNAL_LAST_STATE);
    }
}

static
void
nci_sm_set_next_state(
    NciSmObject* self,
    NciState* state)
{
    NciSm* sm = &self->sm;

    if (sm->next_state != state && state) {
        GDEBUG("Next state %s -> %s", sm->next_state->name, state->name);
        sm->next_state = state;
        nci_sm_queue_signal(self, SIGNAL_NEXT_STATE);
    }
}

static
NciState*
nci_sm_state_by_id(
    NciSmObject* self,
    NCI_STATE id)
{
    const GPtrArray* states = self->states;
    const guint index = (guint)id;

    if (index < states->len) {
        gpointer state = states->pdata[index];

        if (state) {
            return NCI_STATE(state);
        }
    }
    GWARN("Unknown state %d", id);
    return NULL;
}

static
void
nci_sm_stall_internal(
    NciSmObject* self,
    NCI_STALL type)
{
    NciSmIo* io = self->sm.io;
    NciState* state = nci_sm_state_by_id(self, (type == NCI_STALL_STOP) ?
            NCI_STATE_STOP : NCI_STATE_ERROR);

    if (G_LIKELY(io)) {
        io->cancel(io);
    }
    nci_sm_finish_active_transition(self);
    nci_sm_set_last_state(self, state);
    nci_sm_set_next_state(self, state);
    if (self->active_state != state) {
        if (self->active_state) {
            nci_state_leave(self->active_state);
        }
        self->active_state = state;
        nci_state_enter(state, NULL);
    }
}

static
void
nci_sm_enter_state_internal(
    NciSmObject* self,
    NciState* state,
    NciParam* param)
{
    NciTransition* next_transition;
    const gboolean was_busy = self->active_transition != NULL;

    /*
     * Protect against nci_sm_switch_to() being invoked by
     * nci_state_enter() or nci_state_reenter()
     */
    self->entering_state++;

    /* Entering any state terminates the transition */
    nci_sm_finish_active_transition(self);

    /* Activate the new state */
    if (state == self->active_state) {
        nci_state_reenter(state, param);
    } else {
        if (self->active_state) {
            nci_state_leave(self->active_state);
        }
        self->active_state = state;
        nci_state_enter(state, param);
    }

    /* Start the next transition if there is any */
    next_transition = self->next_transition;
    self->next_transition = NULL;
    if (next_transition && next_transition->dest == state) {
        nci_transition_unref(next_transition);
        next_transition = NULL;
    }

    if (next_transition) {
        nci_sm_start_transition(self, next_transition);
        nci_transition_unref(next_transition);
    }

    nci_sm_set_last_state(self, state);
    if (!self->active_transition) {
        nci_sm_set_next_state(self, state);
    }

    if ((self->active_transition != NULL) != was_busy) {
        nci_sm_queue_signal(self, SIGNAL_BUSY);
    }

    /* Allow direct nci_sm_switch_to() calls */
    self->entering_state--;
}

/*
 * We can't directly connect the provided callback because it expects
 * the first parameter to point to NciSm part of NciSmObject but glib
 * will invoke it with NciSmObject pointer as the first parameter. We
 * need to replace the source.
 */

static
void
nci_sm_state_closure_cb(
    NciSmObject* self,
    NciSmClosure* closure)
{
    closure->func.state(&self->sm, closure->user_data);
}

static
void
nci_sm_intf_activation_closure_cb(
    NciSmObject* self,
    const NciIntfActivationNtf* ntf,
    NciSmClosure* closure)
{
    closure->func.intf_activation(&self->sm, ntf, closure->user_data);
}

static
void
nci_sm_initialized_closure_cb(
    NciSmObject* self,
    NciCorePause* pause,
    GBytes* data,
    NciSmClosure* closure)
{
    closure->func.initialized(&self->sm, pause, data, closure->user_data);
}

static
void
nci_sm_prediscover_closure_cb(
    NciSmObject* self,
    NciCorePause* pause,
    NciSmClosure* closure)
{
    closure->func.prediscover(&self->sm, pause, closure->user_data);
}

static
gulong
nci_sm_add_signal_handler(
    NciSm* sm,
    NCI_SM_SIGNAL signal,
    GCallback cb,
    GCallback handler,
    void* user_data)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self) && G_LIKELY(handler)) {
        NciSmClosure* closure = (NciSmClosure*)
            g_closure_new_simple(sizeof(NciSmClosure), NULL);

        closure->cclosure.closure.data = closure;
        closure->cclosure.callback = cb;
        closure->func.cb = handler;
        closure->user_data = user_data;

        return g_signal_connect_closure_by_id(self, nci_sm_signals[signal], 0,
            &closure->cclosure.closure, FALSE);
    }
    return 0;
}

static
void
nci_sm_parse_config(
    NciSm* sm,
    GKeyFile* config)
{
    /* Technologies */
    char* sval = g_key_file_get_string(config, CONFIG_SECTION,
        CONFIG_ENTRY_TECHNOLOGIES, NULL);

    if (sval) {
        static const NciTechOption nci_tech_options[] = {
            { CONFIG_TECH_TYPE_A, NCI_TECH_A },
            { CONFIG_TECH_TYPE_B, NCI_TECH_B },
            { CONFIG_TECH_TYPE_F, NCI_TECH_F },
            { CONFIG_TECH_TYPE_V, NCI_TECH_V },
            { CONFIG_TECH_POLL_A, NCI_TECH_A_POLL },
            { CONFIG_TECH_POLL_B, NCI_TECH_B_POLL },
            { CONFIG_TECH_POLL_F, NCI_TECH_F_POLL },
            { CONFIG_TECH_POLL_V, NCI_TECH_V_POLL },
            { CONFIG_TECH_LISTEN_A, NCI_TECH_A_LISTEN },
            { CONFIG_TECH_LISTEN_B, NCI_TECH_B_LISTEN },
            { CONFIG_TECH_LISTEN_F, NCI_TECH_F_LISTEN },
            { CONFIG_TECH_LISTEN_V, NCI_TECH_V_LISTEN }
        };

        char** techs = g_strsplit_set(sval, CONFIG_LIST_SEPARATORS, -1);
        char** val = techs;

        sm->techs = NCI_TECH_NONE;
        for (val = techs; *val; val++) {
            const NciTechOption* opt = NULL;
            guint i;

            g_strstrip(*val);
            for (i = 0; i < G_N_ELEMENTS(nci_tech_options); i++) {
                if (!g_ascii_strcasecmp(*val, nci_tech_options[i].name)) {
                    opt = nci_tech_options + i;
                    break;
                }
            }

            if (opt) {
                GDEBUG("  %s", opt->name);
                sm->techs |= opt->tech;
            } else {
                GWARN("Unexpected technology '%s' in configuration", *val);
            }
        }
        if (!sm->techs) {
            sm->techs = NCI_TECH_DEFAULT;
        }
        g_strfreev(techs);
        g_free(sval);
    }

    /* LA_NFCID1 */
    sval = g_key_file_get_string(config, CONFIG_SECTION,
        CONFIG_ENTRY_LA_NFCID1, NULL);
    if (sval) {
        NciNfcid1* nfcid1 = &nci_sm_object_cast(sm)->default_la_nfcid1;
        const gsize len = strlen(g_strstrip(sval));

        /* NFCID1 can be 4, 7, or 10 bytes long */
        switch (len) {
        case 0:
            memset(nfcid1, 0, sizeof(*nfcid1));
            GDEBUG("  LA_NFCID1 (dynamic)");
            break;
        case 8: case 14: case 20:
            if (gutil_hex2bin(sval, len, nfcid1->bytes)) {
                nfcid1->len = len/2;
                sm->la_nfcid1 = *nfcid1;
                GDEBUG("  LA_NFCID1 %s", nci_nfcid1_dynamic(nfcid1) ?
                    "(dynamic)" : sval);
                break;
            } else {
                /* Undo potential damage */
                memset(nfcid1, 0, sizeof(*nfcid1));
            }
            /* fallthrough */
        default:
            GWARN("Invalid LA_NFCID1 '%s' in configuration", sval);
            break;
        }
        g_free(sval);
    }

    /* LI_A_HB */
    sval = g_key_file_get_string(config, CONFIG_SECTION,
        CONFIG_ENTRY_LI_A_HB, NULL);
    if (sval) {
        const gsize len = strlen(g_strstrip(sval));
        NciAtsHb hb;

        if (len <= 2*sizeof(hb.bytes) && gutil_hex2bin(sval, len, hb.bytes)) {
            NciAtsHb* out =  &nci_sm_object_cast(sm)->default_li_a_hb;

            GDEBUG("  %s %s", CONFIG_ENTRY_LI_A_HB, len ? sval : "(none)");
            out->len = (guint8)(len / 2);
            memcpy(out->bytes, hb.bytes, out->len);
            if (out->len < sizeof(out->bytes)) {
                memset(out->bytes + out->len, 0, sizeof(out->bytes) - len);
            }
        } else {
            GWARN("Invalid %s '%s' in configuration",
                CONFIG_ENTRY_LI_A_HB, sval);
        }
        g_free(sval);
    }
}

static
void
nci_sm_load_config(
    NciSm* sm)
{
    if (nci_sm_config_file &&
        g_file_test(nci_sm_config_file, G_FILE_TEST_EXISTS)) {
        GError* error = NULL;
        GKeyFile* config = g_key_file_new();

        if (g_key_file_load_from_file(config, nci_sm_config_file,
            G_KEY_FILE_NONE, &error)) {
            GDEBUG("Parsing %s", nci_sm_config_file);
            nci_sm_parse_config(sm, config);
        } else {
            GERR("Error loading %s: %s", nci_sm_config_file, error->message);
            g_error_free(error);
        }
        g_key_file_unref(config);
    }
}

static
void
nci_sm_restart(
    NciSm* sm)
{
    if (sm->next_state->state > NCI_RFST_IDLE) {
        nci_sm_switch_to(sm, NCI_RFST_IDLE);
    }
}

/*==========================================================================*
 * Pause
 *==========================================================================*/

static
NciCorePause*
nci_sm_pause_new(
    NciSmObject* self)
{
    NciCorePause* pause = g_slice_new0(NciCorePause);

    pause->ref_count = 1;
    pause->sm_ref = gutil_weakref_ref(self->ref);
    return pause;
}

static
void
nci_sm_pause_finalize(
    NciCorePause* pause)
{
    gutil_weakref_unref(pause->sm_ref);
    gutil_slice_free(pause);
}

NciCorePause*
nci_core_pause_ref(
    NciCorePause* pause) /* Since 1.2.1 */
{
    if (G_LIKELY(pause)) {
        pause->ref_count++;
    }
    return pause;
}

void
nci_core_pause_unref(
    NciCorePause* pause) /* Since 1.2.1 */
{
    if (G_LIKELY(pause) && !(--(pause->ref_count))) {
        NciSmObject* obj = gutil_weakref_get(pause->sm_ref);

        if (obj) {
            /* Resume the paused transaction */
            if (obj->pause == pause) {
                obj->pause = NULL;
                nci_transition_resume(obj->active_transition);
            }
            g_object_unref(obj);
        }
        nci_sm_pause_finalize(pause);
    }
}

static
void
nci_sm_emit_pause_signal(
    NciSmObject* self,
    NCI_SM_SIGNAL sig,
    GBytes* data)
{
    NciCorePause* pause = nci_sm_pause_new(self);
    const guint pause_transition_id = self->transition_id;

    self->pause = NULL;
    g_object_ref(self);
    g_signal_emit(self, nci_sm_signals[sig], 0, pause, data);
    if (pause->ref_count > 1) {
        /*
         * The pause has actually been requested. Make sure that the
         * transaction that emitted the signal is still active.
         */
        if (!self->pause && self->active_transition &&
            self->transition_id == pause_transition_id) {
            self->pause = pause;
            nci_transition_pause(self->active_transition);
        }
        /* Drop our reference */
        nci_core_pause_unref(pause);
    } else {
        /* Let the transition to continue */
        nci_sm_pause_finalize(pause);
    }
    g_object_unref(self);
}

/*==========================================================================*
 * Interface
 *==========================================================================*/

NciState*
nci_sm_enter_state(
    NciSm* sm,
    NCI_STATE id,
    NciParam* param)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        NciState* state = nci_sm_state_by_id(self, id);

        if (state) {
            nci_param_ref(param);
            nci_sm_enter_state_internal(self, state, param);
            nci_param_unref(param);
            nci_sm_emit_pending_signals(self);
            return state;
        }
    }
    return NULL;
}

static
void
nci_sm_switch_internal(
    NciSmObject* self,
    NciState* next)
{
    NciSm* sm = &self->sm;

    if (sm->next_state != next) {
        const gboolean was_busy = self->active_transition != NULL;

        if (self->next_transition) {
            nci_transition_unref(self->next_transition);
            self->next_transition = NULL;
        }

        if (self->active_transition) {
            NciState* dest = self->active_transition->dest;

            if (dest != next) {
                self->next_transition =
                    nci_state_get_transition(dest, next->state);
                if (self->next_transition) {
                    nci_transition_ref(self->next_transition);
                    nci_sm_set_next_state(self, next);
                } else if (NCI_IS_INTERNAL_STATE(next->state)) {
                    /* Internal states are entered without transition
                     * and take no parameters */
                    nci_sm_enter_state_internal(self, next, NULL);
                } else {
                    GERR("No transition %s -> %s", dest->name, next->name);
                    nci_sm_stall_internal(self, NCI_STALL_ERROR);
                }
            }
        } else {
            NciTransition* direct_transition =
                nci_state_get_transition(sm->last_state, next->state);

            if (direct_transition) {
                /* Found direct transition */
                if (nci_sm_start_transition(self, direct_transition)) {
                    nci_sm_set_next_state(self, next);
                } else {
                    nci_sm_stall_internal(self, NCI_STALL_ERROR);
                }
            } else if (NCI_IS_INTERNAL_STATE(next->state)) {
                /* Internal states are entered without transition and
                 * take no parameters. */
                nci_sm_enter_state_internal(self, next, NULL);
            } else {
                /* Switch to idle state first */
                NciTransition* transition_to_idle =
                    nci_state_get_transition(sm->last_state, NCI_RFST_IDLE);

                if (!transition_to_idle) {
                    /* No direct transition to IDLE, must reset */
                    transition_to_idle = self->reset_transition;
                }
                if (nci_sm_start_transition(self, transition_to_idle)) {
                    NciState* idle = nci_sm_state_by_id(self, NCI_RFST_IDLE);

                    if (next->state == NCI_RFST_IDLE) {
                        nci_sm_set_next_state(self, idle);
                    } else {
                        self->next_transition =
                            nci_state_get_transition(idle, next->state);
                        if (self->next_transition) {
                            nci_transition_ref(self->next_transition);
                            nci_sm_set_next_state(self, next);
                        } else {
                            GERR("No transition %s -> %s", idle->name,
                                next->name);
                            nci_sm_stall_internal(self, NCI_STALL_ERROR);
                        }
                    }
                } else {
                    nci_sm_stall_internal(self, NCI_STALL_ERROR);
                }
            }
        }

        if ((self->active_transition != NULL) != was_busy) {
            nci_sm_queue_signal(self, SIGNAL_BUSY);
        }

        nci_sm_emit_pending_signals(self);
    }
}

static
void
nci_sm_switch_destroy(
    gpointer user_data)
{
    NciSmSwitch* data = user_data;

    nci_state_unref(data->state);
    g_slice_free1(sizeof(*data), data);
}

static
gboolean
nci_sm_switch_proc(
    gpointer user_data)
{
    NciSmSwitch* data = user_data;
    NciSmObject* self = data->obj;

    self->pending_switch_id = 0;
    nci_sm_switch_internal(self, data->state);
    return G_SOURCE_REMOVE;
}

void
nci_sm_switch_to(
    NciSm* sm,
    NCI_STATE id)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        NciState* state = nci_sm_state_by_id(self, id);

        if (G_LIKELY(state)) {
            /* Cancel previously scheduled switch */
            gutil_source_clear(&self->pending_switch_id);
            if (self->entering_state) {
                /* Will do it later on a fresh stack */
                NciSmSwitch* data = g_slice_new(NciSmSwitch);

                data->obj = self;
                data->state = nci_state_ref(state);
                self->pending_switch_id =
                    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE,
                        nci_sm_switch_proc, data, nci_sm_switch_destroy);
            } else {
                nci_sm_switch_internal(self, state);
            }
        }
    }
}

void
nci_sm_stall(
    NciSm* sm,
    NCI_STALL type)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        const gboolean was_busy = self->active_transition != NULL;

        nci_sm_stall_internal(self, type);
        if ((self->active_transition != NULL) != was_busy) {
            nci_sm_queue_signal(self, SIGNAL_BUSY);
        }

        nci_sm_emit_pending_signals(self);
    }
}

/*==========================================================================*
 * Interface for NciCore
 *==========================================================================*/

NciSm*
nci_sm_new(
    NciSmIo* io)
{
    NciSmObject* self = g_object_new(THIS_TYPE, NULL);
    NciSm* sm = &self->sm;
    NciTransition* deactivate_to_idle;
    NciTransition* deactivate_to_discovery;

    sm->io = io;

    /* Default setup */
    nci_sm_add_new_state(sm, nci_state_idle_new);
    nci_sm_add_new_state(sm, nci_state_discovery_new);
    nci_sm_add_new_state(sm, nci_state_listen_active_new);
    nci_sm_add_new_state(sm, nci_state_listen_sleep_new);
    nci_sm_add_new_state(sm, nci_state_poll_active_new);
    nci_sm_add_new_state(sm, nci_state_w4_all_discoveries_new);
    nci_sm_add_new_state(sm, nci_state_w4_host_select_new);

    /*
     * Reset transition could be added to the internal states, i.e.
     * NCI_STATE_INIT, NCI_STATE_ERROR and NCI_STATE_STOP but it's
     * not really necessary. If the last state doesn't know where
     * to go, reset transition is applied anyway and state machine
     * then happily continues from NCI_RFST_IDLE state. So the end
     * result would be the same as if we didn't add any transitions
     * to the internal states.
     */
    self->reset_transition = nci_transition_reset_new(sm);

    /* Reusable deactivate_to_idle */
    deactivate_to_idle = nci_transition_deactivate_to_idle_new(sm);
    nci_sm_add_transition(sm, NCI_RFST_DISCOVERY, deactivate_to_idle);
    nci_sm_add_transition(sm, NCI_RFST_W4_ALL_DISCOVERIES, deactivate_to_idle);
    nci_sm_add_transition(sm, NCI_RFST_W4_HOST_SELECT, deactivate_to_idle);
    nci_sm_add_transition(sm, NCI_RFST_LISTEN_SLEEP, deactivate_to_idle);
    nci_transition_unref(deactivate_to_idle);

    /* Reusable deactivate_to_discovery */
    deactivate_to_discovery = nci_transition_deactivate_to_discovery_new(sm);
    nci_sm_add_transition(sm, NCI_RFST_POLL_ACTIVE, deactivate_to_discovery);
    nci_sm_add_transition(sm, NCI_RFST_LISTEN_ACTIVE, deactivate_to_discovery);
    nci_transition_unref(deactivate_to_discovery);

    /* And these are not reusable */
    nci_sm_add_new_transition(sm, NCI_RFST_IDLE,
        nci_transition_idle_to_discovery_new);
    nci_sm_add_new_transition(sm, NCI_RFST_POLL_ACTIVE,
        nci_transition_poll_active_to_idle_new);
    nci_sm_add_new_transition(sm, NCI_RFST_LISTEN_ACTIVE,
        nci_transition_listen_active_to_idle_new);

    nci_sm_load_config(sm);
    return sm;
}

void
nci_sm_free(
    NciSm* sm)
{
    gutil_object_unref(nci_sm_object_cast(sm));
}

void
nci_sm_reset(
    NciSm* sm)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        NciState* init = nci_sm_state_by_id(self, NCI_STATE_INIT);
        NciState* idle = nci_sm_state_by_id(self, NCI_RFST_IDLE);

        /* Cancel queued actions */
        gutil_source_clear(&self->pending_switch_id);
        if (self->next_transition) {
            nci_transition_unref(self->next_transition);
            self->next_transition = NULL;
        }
        nci_sm_enter_state_internal(self, init, NULL);
        nci_sm_switch_internal(self, idle);
        nci_sm_emit_pending_signals(self);
    }
}

gboolean
nci_sm_busy(
    NciSm* sm)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    return G_LIKELY(self) && self->active_transition;
}

void
nci_sm_set_op_mode(
    NciSm* sm,
    NCI_OP_MODE op_mode)
{
    if (G_LIKELY(sm) && sm->op_mode != op_mode) {
        /*
         * If we are really changing the mode, we need to reconfigure NFCC
         * with RF_DISCOVER_MAP_CMD and RF_SET_LISTEN_MODE_ROUTING_CMD, which
         * must be done in RFST_IDLE state. Therefore, we need to switch to
         * RFST_IDLE if we are not there yet.
         */
        GDEBUG("Mode 0x%02x => 0x%02x", sm->op_mode, op_mode);
        sm->op_mode = op_mode;
        nci_sm_restart(sm);
    }
}

NCI_TECH
nci_sm_set_tech(
    NciSm* sm,
    NCI_TECH tech)
{
    const NCI_TECH valid_techs = (tech & NCI_TECH_ALL);

    if (G_LIKELY(sm) && sm->techs != valid_techs) {
        /*
         * If we are really changing the mode, we need to reconfigure NFCC
         * with RF_DISCOVER_MAP_CMD and RF_SET_LISTEN_MODE_ROUTING_CMD, which
         * must be done in RFST_IDLE state. Therefore, we need to switch to
         * RFST_IDLE if we are not there yet.
         */
        GDEBUG("Tech 0x%04x => 0x%04x", sm->techs, valid_techs);
        sm->techs = valid_techs;
        nci_sm_restart(sm);
        return valid_techs;
    }
    return NCI_TECH_NONE;
}

/*
 * N.B. This internal function is called by nci_core_set_params() which
 * detects the changes and, if necessary, restarts the state machine to
 * reconfigure NFCC (i.e. there's no need to restart it here)
 */
void
nci_sm_set_la_nfcid1(
    NciSm* sm,
    const NciNfcid1* nfcid1)
{
    if (G_LIKELY(sm)) {
        NciNfcid1* out = &sm->la_nfcid1;

        if (nfcid1) {
            /*
             * NFCID1 can be 4, 7, or 10 bytes long, or, as a special case,
             * empty (interpreted as dynamic)
             */
            switch (nfcid1->len) {
            case 0: case 4: case 7: case 10:
                if (!nci_nfcid1_equal(nfcid1, out)) {
                    const gboolean dynamic = nci_nfcid1_dynamic(nfcid1);

#if GUTIL_LOG_DEBUG
                    if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                        char* tmp = NULL;

                        GDEBUG("LA_NFCID1 => %s", dynamic ? "(dynamic)" :
                            (tmp = gutil_bin2hex(nfcid1->bytes, nfcid1->len,
                             FALSE)));
                        g_free(tmp);
                    }
#endif
                    if (dynamic) {
                        out->len = 0;
                    } else {
                        memcpy(out->bytes, nfcid1->bytes,
                            out->len = nfcid1->len);
                    }

                    /* Clear the remaining part */
                    memset(out->bytes + out->len, 0,
                        sizeof(out->bytes) - out->len);
                }
            }
        } else {
            /* Reset to default */
            GDEBUG("LA_NFCID1 => (default)");
            *out = nci_sm_object_cast(sm)->default_la_nfcid1;
        }
    }
}

/*
 * N.B. This internal function is called by nci_core_set_params() which
 * detects the changes and, if necessary, restarts the state machine to
 * reconfigure NFCC (i.e. there's no need to restart it here)
 */
void
nci_sm_set_li_a_hb(
    NciSm* sm,
    const NciAtsHb* hb)
{
    if (G_LIKELY(sm)) {
        NciAtsHb* out = &sm->li_a_hb;

        if (hb) {
#if GUTIL_LOG_DEBUG
            if (GLOG_ENABLED(GLOG_LEVEL_DEBUG)) {
                char* tmp = NULL;

                GDEBUG("LI_A_HB => %s", (!hb->len) ? "(empty)" :
                    (tmp = gutil_bin2hex(hb->bytes, hb->len, FALSE)));
                g_free(tmp);
            }
#endif
            out->len = MIN(hb->len, sizeof(hb->bytes));
            memcpy(out->bytes, hb->bytes, out->len);
            if (out->len < sizeof(hb->bytes)) {
                memset(out->bytes + out->len, 0, sizeof(hb->bytes) - out->len);
            }
        } else {
            /* Reset to default */
            GDEBUG("LI_A_HB => (default)");
            *out = nci_sm_object_cast(sm)->default_li_a_hb;
        }
    }
}

void
nci_sm_handle_ntf(
    NciSm* sm,
    guint8 gid,
    guint8 oid,
    const GUtilData* data)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (self) {
        if (self->active_transition) {
            nci_transition_handle_ntf(self->active_transition, gid, oid, data);
        } else {
            GASSERT(sm->last_state);
            nci_state_handle_ntf(sm->last_state, gid, oid, data);
        }
    }
}

void
nci_sm_add_state(
    NciSm* sm,
    NciState* state)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self) && G_LIKELY(state)) {
        GPtrArray* states = self->states;

        if (states->len <= state->state) {
            g_ptr_array_set_size(states, state->state + 1);
        }
        if (states->pdata[state->state] != state) {
            nci_state_unref(states->pdata[state->state]);
            states->pdata[state->state] = nci_state_ref(state);
        }
    }
}

void
nci_sm_add_transition(
    NciSm* sm,
    NCI_STATE state,
    NciTransition* transition)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self) && G_LIKELY(transition)) {
        NciState* src = nci_sm_state_by_id(self, state);

        if (G_LIKELY(src)) {
            g_ptr_array_add(self->transitions, nci_transition_ref(transition));
            nci_state_add_transition(src, transition);
        }
    }
}

gulong
nci_sm_add_last_state_handler(
    NciSm* sm,
    NciSmFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_LAST_STATE,
        G_CALLBACK(nci_sm_state_closure_cb),
        G_CALLBACK(func), user_data);
}

gulong
nci_sm_add_next_state_handler(
    NciSm* sm,
    NciSmFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_NEXT_STATE,
        G_CALLBACK(nci_sm_state_closure_cb),
        G_CALLBACK(func), user_data);
}

gulong
nci_sm_add_busy_handler(
    NciSm* sm,
    NciSmFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_BUSY,
        G_CALLBACK(nci_sm_state_closure_cb),
        G_CALLBACK(func), user_data);
}

gulong
nci_sm_add_intf_activated_handler(
    NciSm* sm,
    NciSmIntfActivationFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_INTF_ACTIVATED,
        G_CALLBACK(nci_sm_intf_activation_closure_cb),
        G_CALLBACK(func), user_data);
}

gulong
nci_sm_add_initialized_handler(
    NciSm* sm,
    NciSmInitializedFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_INITIALIZED,
        G_CALLBACK(nci_sm_initialized_closure_cb),
        G_CALLBACK(func), user_data);
}

gulong
nci_sm_add_prediscover_handler(
    NciSm* sm,
    NciSmPreDiscoverFunc func,
    void* user_data)
{
    return nci_sm_add_signal_handler(sm, SIGNAL_PREDISCOVER,
        G_CALLBACK(nci_sm_prediscover_closure_cb),
        G_CALLBACK(func), user_data);
}

void
nci_sm_remove_handler(
    NciSm* sm,
    gulong id)
{
    if (G_LIKELY(id)) {
        NciSmObject* self = nci_sm_object_cast(sm);

        if (G_LIKELY(self)) {
            g_signal_handler_disconnect(self, id);
        }
    }
}

void
nci_sm_remove_handlers(
    NciSm* sm,
    gulong* ids,
    guint count)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        gutil_disconnect_handlers(self, ids, count);
    }
}

/*==========================================================================*
 * Interface for states and transitions
 *==========================================================================*/

NciSar*
nci_sm_sar(
    NciSm* sm)
{
    return (G_LIKELY(sm) && G_LIKELY(sm->io)) ? sm->io->sar : NULL;
}

void
nci_sm_add_weak_pointer(
    NciSm** ptr)
{
    if (G_LIKELY(ptr)) {
        NciSmObject* self = nci_sm_object_cast(*ptr);

        if (self) {
            g_object_weak_ref(&self->object, nci_sm_weak_pointer_notify, ptr);
        }
    }
}

void
nci_sm_remove_weak_pointer(
    NciSm** ptr)
{
    if (G_LIKELY(ptr)) {
        NciSmObject* self = nci_sm_object_cast(*ptr);

        if (self) {
            g_object_weak_unref(&self->object, nci_sm_weak_pointer_notify, ptr);
            *ptr = NULL;
        }
    }
}

void
nci_sm_initialized(
    NciSm* sm,
    GBytes* data)
{
    nci_sm_emit_pause_signal(nci_sm_object_cast(sm), SIGNAL_INITIALIZED, data);
}

void
nci_sm_prediscover(
    NciSm* sm)
{
    nci_sm_emit_pause_signal(nci_sm_object_cast(sm), SIGNAL_PREDISCOVER, NULL);
}

gboolean
nci_sm_supports_protocol(
    NciSm* sm,
    NCI_PROTOCOL protocol)
{
    switch (protocol) {
    case NCI_PROTOCOL_T2T:
    case NCI_PROTOCOL_T5T:
        return sm && (sm->op_mode & NFC_OP_MODE_RW);
    case NCI_PROTOCOL_ISO_DEP:
        return sm && (sm->op_mode & (NFC_OP_MODE_RW | NFC_OP_MODE_CE));
    case NCI_PROTOCOL_NFC_DEP:
        return sm && (sm->op_mode & NFC_OP_MODE_PEER);
    case NCI_PROTOCOL_UNDETERMINED:
    case NCI_PROTOCOL_T1T:
    case NCI_PROTOCOL_T3T:
    case NCI_PROTOCOL_PROPRIETARY:
        break;
    }
    return FALSE;
}

gboolean
nci_sm_active_transition(
    NciSm* sm,
    NciTransition* transition)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    return G_LIKELY(self) && G_LIKELY(transition) &&
        self->active_transition == transition;
}

NciState*
nci_sm_get_state(
    NciSm* sm,
    NCI_STATE id)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    return G_LIKELY(self) ? nci_sm_state_by_id(self, id) : NULL;
}

gboolean
nci_sm_send_command(
    NciSm* sm,
    guint8 gid,
    guint8 oid,
    GBytes* payload,
    NciSmResponseFunc resp,
    gpointer user_data)
{
    if (G_LIKELY(sm)) {
        NciSmIo* io = sm->io;

        if (G_LIKELY(io)) {
            return io->send(io, gid, oid, payload, resp, user_data);
        }
    }
    return FALSE;
}

gboolean
nci_sm_send_command_static(
    NciSm* sm,
    guint8 gid,
    guint8 oid,
    const void* payload,
    gsize payload_len,
    NciSmResponseFunc resp,
    gpointer user_data)
{
    gboolean ok = FALSE;

    if (G_LIKELY(sm)) {
        NciSmIo* io = sm->io;

        if (G_LIKELY(io)) {
            GBytes* bytes = g_bytes_new_static(payload, payload_len);

            ok = io->send(io, gid, oid, bytes, resp, user_data);
            g_bytes_unref(bytes);
        }
    }
    return ok;
}

void
nci_sm_intf_activated(
    NciSm* sm,
    const NciIntfActivationNtf* ntf)
{
    NciSmObject* self = nci_sm_object_cast(sm);

    if (G_LIKELY(self)) {
        NciSar* sar = nci_sm_sar(sm);

        nci_sar_set_max_data_payload_size(sar, ntf->max_data_packet_size);
        nci_sar_set_initial_credits(sar, NCI_STATIC_RF_CONN_ID,
            ntf->num_credits);
        g_signal_emit(self, nci_sm_signals[SIGNAL_INTF_ACTIVATED], 0, ntf);
    }
}

/*==========================================================================*
 * Notification handlers
 *==========================================================================*/

void
nci_sm_handle_conn_credits_ntf(
    NciSm* sm,
    const GUtilData* payload)
{
    NciSar* sar = (sm && sm->io) ? sm->io->sar : NULL;

    if (sar) {
        /*
         * [NFCForum-TS-NCI-1.0]
         * Table 17: Control Messages for Connection Credit Management
         *
         * +=========================================================+
         * | Offset | Size | Description                             |
         * +=========================================================+
         * | 0      | 1    | Number of Entries (n)                   |
         * | 1      | 2*n  | Entries                                 |
         * |        |      +-----------------------------------------+
         * |        |      | Size | Description                      |
         * |        |      +-----------------------------------------+
         * |        |      |  1   | Conn ID                          |
         * |        |      |  1   | Credits                          |
         * +=========================================================+
         */
        if (payload->size > 0) {
            const guint n = payload->bytes[0];

            if (payload->size >= (1 + 2 * n)) {
                const guint8* entry = payload->bytes + 1;
                guint i;

                GDEBUG("CORE_CONN_CREDITS_NTF");
                for (i = 0; i < n; i++, entry += 2) {
                    nci_sar_add_credits(sar, entry[0], entry[1]);
                }
                return;
            }
        }
        GWARN("Failed to parse CORE_CONN_CREDITS_NTF");
        nci_sm_error(sm);
    }
}

void
nci_sm_handle_rf_deactivate_ntf(
    NciSm* sm,
    const GUtilData* payload)
{
    NciRfDeactivateNtf ntf;

    if (nci_parse_rf_deactivate_ntf(&ntf, payload)) {
        switch (ntf.type) {
        case NCI_DEACTIVATE_TYPE_IDLE:
            nci_sm_enter_state(sm, NCI_RFST_IDLE, NULL);
            return;
        case NCI_DEACTIVATE_TYPE_DISCOVERY:
            nci_sm_enter_state(sm, NCI_RFST_DISCOVERY, NULL);
            return;
        case NCI_DEACTIVATE_TYPE_SLEEP:
        case NCI_DEACTIVATE_TYPE_SLEEP_AF:
            /* These have to be handled by the state or transition */
            break;
        }
    }
    nci_sm_error(sm);
}

/*==========================================================================*
 * Internals
 *==========================================================================*/

static
void
nci_sm_object_init(
    NciSmObject* self)
{
    NciSm* sm = &self->sm;

    /* Only poll modes by default */
    sm->op_mode = NFC_OP_MODE_RW | NFC_OP_MODE_POLL;
    sm->techs = NCI_TECH_DEFAULT;
    self->ref = gutil_weakref_new(self);
    self->transitions = g_ptr_array_new_with_free_func((GDestroyNotify)
        nci_transition_unref);
    self->states = g_ptr_array_new_full(NCI_CORE_STATES, (GDestroyNotify)
        nci_state_unref);

    /* Internal states are always there */
    self->active_state = sm->last_state = sm->next_state =
    nci_sm_add_new_state(sm, nci_state_init_new);
    nci_sm_add_new_state(sm, nci_state_error_new);
    nci_sm_add_new_state(sm, nci_state_stop_new);

    /* Enter the initial state */
    nci_state_enter(self->active_state, NULL);
}

static
void
nci_sm_object_finalize(
    GObject* object)
{
    NciSmObject* self = THIS(object);
    NciSm* sm = &self->sm;

    self->pause = NULL;
    gutil_weakref_unref(self->ref);
    gutil_source_remove(self->pending_switch_id);
    nci_sm_finish_active_transition(self);
    nci_state_leave(self->active_state);
    if (sm->rf_interfaces) {
        g_bytes_unref(sm->rf_interfaces);
    }
    nci_transition_unref(self->next_transition);
    g_ptr_array_free(self->transitions, TRUE);
    g_ptr_array_free(self->states, TRUE);
    nci_transition_unref(self->reset_transition);
    G_OBJECT_CLASS(PARENT_CLASS)->finalize(object);
}

static
void
nci_sm_object_class_init(
    NciSmObjectClass* klass)
{
    GType type = G_OBJECT_CLASS_TYPE(klass);

    G_OBJECT_CLASS(klass)->finalize = nci_sm_object_finalize;
    nci_sm_signals[SIGNAL_LAST_STATE] =
        g_signal_new(SIGNAL_LAST_STATE_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    nci_sm_signals[SIGNAL_NEXT_STATE] =
        g_signal_new(SIGNAL_NEXT_STATE_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    nci_sm_signals[SIGNAL_BUSY] =
        g_signal_new(SIGNAL_BUSY_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
    nci_sm_signals[SIGNAL_INTF_ACTIVATED] =
        g_signal_new(SIGNAL_INTF_ACTIVATED_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
            G_TYPE_POINTER);
    nci_sm_signals[SIGNAL_INITIALIZED] =
        g_signal_new(SIGNAL_INITIALIZED_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2,
            G_TYPE_POINTER, G_TYPE_BYTES);
    nci_sm_signals[SIGNAL_PREDISCOVER] =
        g_signal_new(SIGNAL_PREDISCOVER_NAME, type,
            G_SIGNAL_RUN_FIRST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1,
            G_TYPE_POINTER);
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
