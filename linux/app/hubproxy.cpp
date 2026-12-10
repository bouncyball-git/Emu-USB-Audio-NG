// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubproxy.cpp - see hubproxy.h.

#include "hubproxy.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDBusArgument>
#include <QVariantMap>

#include <cstring>

static const char* kService = "org.emusbk.Hub1";
static const char* kPath    = "/org/emusbk/Hub1";
static const char* kIface   = "org.emusbk.Hub1";

// One interface per call rather than a kept proxy: the daemon comes and
// goes (it is a user service), and a stale proxy to a dead name answers
// with errors that read like faults of ours. Constructing one is cheap -
// it is a name, a path and a string - and the app makes a handful of
// calls a second at most.
static QDBusInterface iface() {
    return QDBusInterface(kService, kPath, kIface, QDBusConnection::sessionBus());
}

// ---------------------------------------------------------------------
// The a{sv} replies
// ---------------------------------------------------------------------

static QVariantMap readDict(const QDBusMessage& reply) {
    QVariantMap out;
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) return out;
    const QDBusArgument arg = reply.arguments().first().value<QDBusArgument>();
    arg >> out;
    return out;
}

static void putWide(wchar_t* dst, size_t cch, const QString& s) {
    if (!dst || cch == 0) return;
    const int n = s.toWCharArray(dst);          // no terminator
    dst[(n >= 0 && (size_t)n < cch) ? (size_t)n : cch - 1] = L'\0';
}

// ---------------------------------------------------------------------
// The EmuHubApi entries
// ---------------------------------------------------------------------

static void apiNudge(void) {
    iface().asyncCall(QStringLiteral("Nudge"));
}

static int apiStart(void) {
    // The daemon owns the hub's lifetime; an app that could stop it
    // would be taking the audio away from every other client. Report
    // what is true instead: running when the daemon answers.
    QDBusReply<QString> r = iface().call(QStringLiteral("org.freedesktop.DBus.Properties.Get"));
    return iface().isValid() ? 1 : 0;
}

static void apiStop(void) { /* not the app's to do - see apiStart */ }

static void apiSetLoadProf(int on) {
    iface().asyncCall(QStringLiteral("SetLoadProf"), on != 0);
}

static int apiGetStatus(EmusbkHubStatus* out) {
    if (!out) return 0;
    const unsigned size = out->struct_size ? out->struct_size : (unsigned)sizeof(*out);
    memset(out, 0, size);
    out->struct_size = size;

    QDBusInterface i = iface();
    if (!i.isValid()) return 0;
    const QVariantMap d = readDict(i.call(QStringLiteral("GetStatus")));
    if (d.isEmpty()) return 0;

    out->running             = d.value("running").toBool() ? 1 : 0;
    out->foreign_hub         = d.value("foreign_hub").toBool() ? 1 : 0;
    out->mixer_active        = d.value("mixer_active").toBool() ? 1 : 0;
    out->dest_kind           = d.value("dest_kind").toInt();
    putWide(out->dest_name,      sizeof(out->dest_name)      / sizeof(wchar_t), d.value("dest_name").toString());
    putWide(out->dest_hw_key,    sizeof(out->dest_hw_key)    / sizeof(wchar_t), d.value("dest_hw_key").toString());
    putWide(out->dest_all_names, sizeof(out->dest_all_names) / sizeof(wchar_t), d.value("dest_all_names").toString());
    putWide(out->dest_all_keys,  sizeof(out->dest_all_keys)  / sizeof(wchar_t), d.value("dest_all_keys").toString());
    out->n_members           = d.value("n_members").toInt();
    out->n_live_members      = d.value("n_live_members").toInt();
    out->n_streaming_members = d.value("n_streaming_members").toInt();
    out->bus_rate_hz         = d.value("bus_rate_hz").toInt();
    out->n_capture_routes    = d.value("n_capture_routes").toInt();
    out->n_capture_active    = d.value("n_capture_active").toInt();
    out->pump_running        = d.value("pump_running").toBool() ? 1 : 0;
    out->pump_state          = d.value("pump_state").toInt();
    out->vin_rate            = d.value("vin_rate").toInt();
    out->vin_configured      = d.value("vin_configured").toBool() ? 1 : 0;
    out->n_dests             = d.value("n_dests").toInt();
    out->n_dests_running     = d.value("n_dests_running").toInt();
    out->dest_max_drift_ppm  = d.value("dest_max_drift_ppm").toInt();
    out->dest_sync_locked    = d.value("dest_sync_locked").toBool() ? 1 : 0;
    out->dest_sync_converged = d.value("dest_sync_converged").toBool() ? 1 : 0;
    out->dest_min_backlog    = d.value("dest_min_backlog").toInt();
    out->dest_backlog_target = d.value("dest_backlog_target").toInt();
    out->dest_fb_valid       = d.value("dest_fb_valid").toInt();
    out->underruns           = d.value("underruns").toUInt();
    out->dest_underruns      = d.value("dest_underruns").toUInt();
    out->dest_urb_errors     = d.value("dest_urb_errors").toUInt();
    out->audio_threads_not_rt = d.value("audio_threads_not_rt").toInt();
    return 1;
}

static int apiRecArm(const wchar_t* base_path, int fmt) {
    QDBusReply<int> r = iface().call(QStringLiteral("RecArm"),
                                     QString::fromWCharArray(base_path ? base_path : L""), fmt);
    return r.isValid() ? r.value() : -1;
}
static void apiRecUnarm(void)        { iface().asyncCall(QStringLiteral("RecUnarm")); }
static int  apiRecStart(void)        { QDBusReply<int> r = iface().call(QStringLiteral("RecStart"));
                                       return r.isValid() ? r.value() : -1; }
static void apiRecPause(int paused)  { iface().asyncCall(QStringLiteral("RecPause"), paused != 0); }
static void apiRecStop(void)         { iface().asyncCall(QStringLiteral("RecStop")); }

static int apiRecStatus(EmusbkHubRecStatus* out) {
    if (!out) return 0;
    const unsigned size = out->struct_size ? out->struct_size : (unsigned)sizeof(*out);
    memset(out, 0, size);
    out->struct_size = size;
    QDBusInterface i = iface();
    if (!i.isValid()) return 0;
    const QVariantMap d = readDict(i.call(QStringLiteral("RecStatus")));
    if (d.isEmpty()) return 0;
    out->state      = d.value("state").toInt();
    out->format     = d.value("format").toInt();
    out->rate       = d.value("rate").toInt();
    out->next_index = d.value("next_index").toInt();
    out->frames     = d.value("frames").toULongLong();
    out->bytes      = d.value("bytes").toULongLong();
    out->dropped    = d.value("dropped").toULongLong();
    putWide(out->path, sizeof(out->path) / sizeof(wchar_t), d.value("path").toString());
    return 1;
}

// ---------------------------------------------------------------------

HubProxy::HubProxy(QObject* parent) : QObject(parent) {
    QDBusConnection::sessionBus().connect(kService, kPath, kIface,
                                          QStringLiteral("BoxesChanged"),
                                          this, SIGNAL(boxesChanged()));
}

HubProxy::~HubProxy() {}

void HubProxy::install(EmuModel* m) {
    if (!m) return;
    m->hub_api.nudge         = apiNudge;
    m->hub_api.start         = apiStart;
    m->hub_api.stop          = apiStop;
    m->hub_api.get_status    = apiGetStatus;
    m->hub_api.set_load_prof = apiSetLoadProf;
    m->hub_api.rec_arm       = apiRecArm;
    m->hub_api.rec_unarm     = apiRecUnarm;
    m->hub_api.rec_start     = apiRecStart;
    m->hub_api.rec_pause     = apiRecPause;
    m->hub_api.rec_stop      = apiRecStop;
    m->hub_api.rec_status    = apiRecStatus;
}

bool HubProxy::daemonPresent() const { return iface().isValid(); }

QString HubProxy::version() const {
    QDBusInterface i = iface();
    if (!i.isValid()) return QString();
    const QVariant v = i.property("Version");
    return v.isValid() ? v.toString() : QString();
}

QVector<HubBox> HubProxy::listBoxes() const {
    QVector<HubBox> out;
    QDBusInterface i = iface();
    if (!i.isValid()) return out;
    const QDBusMessage reply = i.call(QStringLiteral("ListBoxes"));
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) return out;

    QDBusArgument arg = reply.arguments().first().value<QDBusArgument>();
    arg.beginArray();
    while (!arg.atEnd()) {
        QVariantMap d;
        arg >> d;
        HubBox b;
        b.key            = d.value("key").toString();
        b.name           = d.value("name").toString();
        b.port           = d.value("port").toString();
        b.instance       = d.value("instance").toString();
        b.firmware       = d.value("firmware").toString();
        b.rate_hz        = d.value("rate_hz").toInt();
        b.quantum        = d.value("quantum").toInt();
        b.out_channels   = d.value("out_channels").toInt();
        b.in_channels    = d.value("in_channels").toInt();
        b.urbs           = d.value("urbs").toInt();
        b.prefer_1ms     = d.value("prefer_1ms").toBool();
        b.out_yielded    = d.value("out_yielded").toBool();
        b.in_yielded     = d.value("in_yielded").toBool();
        b.settings_stale = d.value("settings_stale").toBool();
        out.push_back(b);
    }
    arg.endArray();
    return out;
}

int HubProxy::restartBox(const QString& hwKey) const {
    QDBusReply<int> r = iface().call(QStringLiteral("RestartBox"), hwKey);
    return r.isValid() ? r.value() : -1;
}

int HubProxy::restartAll() const {
    QDBusReply<int> r = iface().call(QStringLiteral("RestartAll"));
    return r.isValid() ? r.value() : 0;
}
