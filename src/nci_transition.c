/*
 * Copyright (C) 2026 Jolla Mobile Ltd
 * Copyright (C) 2019-2026 Slava Monich <slava@monich.com>
 * Copyright (C) 2019-2020 Jolla Ltd.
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
#include "nci_state.h"
#include "nci_sm.h"
#include "nci_log.h"

#include <gutil_misc.h>

struct nci_transition_priv {
    NciSm* sm; /* Weak reference */
    guint timeout_id;
};

#define PARENT_TYPE G_TYPE_OBJECT
#define PARENT_CLASS nci_transition_parent_class
#define THIS(obj) NCI_TRANSITION(obj)
#define THIS_TYPE NCI_TYPE_TRANSITION
#define GET_THIS_CLASS(obj) G_TYPE_INSTANCE_GET_CLASS(obj, THIS_TYPE, \
        NciTransitionClass)

G_DEFINE_ABSTRACT_TYPE(NciTransition, nci_transition, G_TYPE_OBJECT)

/*==========================================================================*
 * Implementation
 *==========================================================================*/

static
const char*
nfc_transition_name(
    NciTransition* self)
{
    NciTransitionClass* klass = GET_THIS_CLASS(self);

    return klass->name ? klass->name : G_OBJECT_CLASS_NAME(klass);
}

static
gboolean
nci_transition_timeout(
    gpointer transition)
{
    NciTransition* self = THIS(transition);
    NciTransitionPriv* priv = self->priv;

    priv->timeout_id = 0;
    GWARN("%s transition timed out", nfc_transition_name(self));
    nci_sm_error(priv->sm);
    return G_SOURCE_REMOVE;
}

/*==========================================================================*
 * Interface
 *==========================================================================*/

NciTransition*
nci_transition_ref(
    NciTransition* self)
{
    if (G_LIKELY(self)) {
        g_object_ref(THIS(self));
    }
    return self;
}

void
nci_transition_unref(
    NciTransition* self)
{
    if (G_LIKELY(self)) {
        g_object_unref(THIS(self));
    }
}

void
nci_transition_init_base(
    NciTransition* self,
    NciSm* sm,
    NciState* dest)
{
    NciTransitionPriv* priv = self->priv;

    self->dest = nci_state_ref(dest);
    priv->sm = sm;
    nci_sm_add_weak_pointer(&priv->sm);
}

NciSm*
nci_transition_sm(
    NciTransition* self)
{
    return G_LIKELY(self) ? self->priv->sm : NULL;
}

void
nci_transition_stall(
    NciTransition* self,
    NCI_STALL stall)
{
    nci_sm_stall(nci_transition_sm(self), stall);
}

gboolean
nci_transition_active(
    NciTransition* self)
{
    return nci_sm_active_transition(nci_transition_sm(self), self);
}

void
nci_transition_finish(
    NciTransition* self,
    NciParam* param)
{
    if (G_LIKELY(self)) {
        NciTransitionPriv* priv = self->priv;

        if (nci_sm_active_transition(priv->sm, self)) {
            nci_sm_enter_state(priv->sm, self->dest->state, param);
        }
    }
}

gboolean
nci_transition_start(
    NciTransition* self)
{
    return G_LIKELY(self) && GET_THIS_CLASS(self)->start(self);
}

void
nci_transition_pause(
    NciTransition* self)
{
    if (G_LIKELY(self) && !self->paused) {
        self->paused = TRUE;
        GDEBUG("%s transition paused", nfc_transition_name(self));
    }
}

void
nci_transition_resume(
    NciTransition* self)
{
    if (G_LIKELY(self) && self->paused) {
        /* It's expected that the resume() method clears the paused flag */
        GET_THIS_CLASS(self)->resume(self);
    }
}

void
nci_transition_finished(
    NciTransition* self)
{
    if (G_LIKELY(self)) {
        GET_THIS_CLASS(self)->finished(self);
    }
}

void
nci_transition_handle_ntf(
    NciTransition* self,
    guint8 gid,
    guint8 oid,
    const GUtilData* payload)
{
    if (G_LIKELY(self)) {
        GET_THIS_CLASS(self)->handle_ntf(self, gid, oid, payload);
    }
}

gboolean
nci_transition_send_command(
    NciTransition* self,
    guint8 gid,
    guint8 oid,
    GBytes* payload,
    NciTransitionResponseFunc resp)
{
    return G_LIKELY(self) && nci_sm_send_command(self->priv->sm,
        gid, oid, payload, (NciSmResponseFunc)resp, self);
}

gboolean
nci_transition_send_command_static(
    NciTransition* self,
    guint8 gid,
    guint8 oid,
    const void* payload,
    gsize payload_len,
    NciTransitionResponseFunc resp)
{
    return G_LIKELY(self) && nci_sm_send_command_static(self->priv->sm,
        gid, oid, payload, payload_len, (NciSmResponseFunc)resp, self);
}

/*
 * [NFCForum-TS-NCI-1.0]
 * Table 62: Control Messages for RF Interface Deactivation
 *
 * RF_DEACTIVATE_CMD
 *
 * +=========================================================+
 * | Offset | Size | Description                             |
 * +=========================================================+
 * | 0      | 1    | Deactivation Type                       |
 * +=========================================================+
 */
gboolean
nci_transition_deactivate_to_idle(
    NciTransition* self,
    NciTransitionResponseFunc resp)
{
    static const guint8 cmd[] = { NCI_DEACTIVATE_TYPE_IDLE };

    GDEBUG("%c RF_DEACTIVATE_CMD (Idle)", DIR_OUT);
    return nci_transition_send_command_static(self, NCI_GID_RF,
        NCI_OID_RF_DEACTIVATE, cmd, sizeof(cmd), resp);
}

gboolean
nci_transition_deactivate_to_discovery(
    NciTransition* self,
    NciTransitionResponseFunc resp)
{
    static const guint8 cmd[] = { NCI_DEACTIVATE_TYPE_DISCOVERY };

    GDEBUG("%c RF_DEACTIVATE_CMD (Discovery)", DIR_OUT);
    return nci_transition_send_command_static(self, NCI_GID_RF,
        NCI_OID_RF_DEACTIVATE, cmd, sizeof(cmd), resp);
}

/*==========================================================================*
 * Methods
 *==========================================================================*/

static
gboolean
nci_transition_default_start(
    NciTransition* self)
{
    NciTransitionPriv* priv = self->priv;
    NciSm* sm = priv->sm;

    /* Start (or restart) the timeout */
    gutil_source_clear(&priv->timeout_id);
    self->paused = FALSE;
    if (sm) {
        NciSmIo* io = sm->io;
        const guint timeout = io->timeout(io);

        if (timeout) {
            /* Give the transition twice as much time */
            priv->timeout_id = g_timeout_add(2 * timeout,
                nci_transition_timeout, self);
        }
        return TRUE;
    }
    return FALSE;
}

static
void
nci_transition_default_resume(
    NciTransition* self)
{
    self->paused = FALSE;
    GDEBUG("%s transition resumed", nfc_transition_name(self));
}

static
void
nci_transition_default_finished(
    NciTransition* self)
{
    NciTransitionPriv* priv = self->priv;

    self->paused = FALSE;
    gutil_source_clear(&priv->timeout_id);
}

static
void
nci_transition_default_handle_ntf(
    NciTransition* self,
    guint8 gid,
    guint8 oid,
    const GUtilData* payload)
{
    switch (gid) {
    case NCI_GID_CORE:
        switch (oid) {
        case NCI_OID_CORE_CONN_CREDITS:
            nci_sm_handle_conn_credits_ntf(self->priv->sm, payload);
            return;
        }
        break;
    }
    GDEBUG("Notification 0x%02x/0x%02x is ignored during %s transition",
        gid, oid, nfc_transition_name(self));
}

/*==========================================================================*
 * Internals
 *==========================================================================*/

static
void
nci_transition_init(
    NciTransition* self)
{
    self->priv = G_TYPE_INSTANCE_GET_PRIVATE(self, THIS_TYPE,
        NciTransitionPriv);
}

static
void
nci_transition_finalize(
    GObject* object)
{
    NciTransition* self = THIS(object);
    NciTransitionPriv* priv = self->priv;

    gutil_source_remove(priv->timeout_id);
    nci_state_unref(self->dest);
    nci_sm_remove_weak_pointer(&priv->sm);
    G_OBJECT_CLASS(PARENT_CLASS)->finalize(object);
}

static
void
nci_transition_class_init(
    NciTransitionClass* klass)
{
    g_type_class_add_private(klass, sizeof(NciTransitionPriv));
    klass->start = nci_transition_default_start;
    klass->resume = nci_transition_default_resume;
    klass->finished = nci_transition_default_finished;
    klass->handle_ntf = nci_transition_default_handle_ntf;
    G_OBJECT_CLASS(klass)->finalize = nci_transition_finalize;
}

/*
 * Local Variables:
 * mode: C
 * c-basic-offset: 4
 * indent-tabs-mode: nil
 * End:
 */
