// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// hubproxy.h - the hub, as the app reaches it: org.emusbk.Hub1 over D-Bus.
//
// The model carries an `EmuHubApi` function table that the platform
// fills (model/emusbk_model.h): on Windows the panel binds the ASIO
// DLL's exports, because the hub runs inside the panel; here the hub
// runs in emusbk-hubd and every entry is one D-Bus call. The table has
// no context pointer, so the proxy is a singleton - one app, one hub.
//
// Nothing here touches USB or the audio path. The app's whole job is to
// write settings the daemon reads and to ask for a status snapshot;
// Nudge is what makes an edit take effect now rather than on the
// daemon's next tick, exactly as on Windows.

#pragma once

#include <QObject>
#include <QString>
#include <QVector>

#include "../../model/emusbk_model.h"

// One box as the daemon runs it (the ListBoxes reply).
struct HubBox {
    QString key;            // hw_<8hex>, the routing key
    QString name;           // "0204 USB"
    QString port;           // "3-5"
    QString instance;       // "usb:3-5:041e:3f19"
    QString firmware;       // "8.04 (19.11.07)", empty when unread
    int     rate_hz       = 0;
    int     quantum       = 0;
    int     out_channels  = 0;
    int     in_channels   = 0;
    int     urbs          = 0;
    bool    prefer_1ms    = false;
    bool    out_yielded   = false;
    bool    in_yielded    = false;
    bool    settings_stale = false;
};

class HubProxy : public QObject {
    Q_OBJECT
public:
    explicit HubProxy(QObject* parent = nullptr);
    ~HubProxy() override;

    // Fill the model's table with these calls. Safe to call once at
    // startup; the entries work whether or not the daemon is up (a call
    // to an absent daemon fails quietly and reports nothing running).
    void install(EmuModel* m);

    bool    daemonPresent() const;
    QString version() const;
    QVector<HubBox> listBoxes() const;
    // 0 done, -1 no such box, -2 deferred (a direction is with another client).
    int     restartBox(const QString& hwKey) const;
    int     restartAll() const;

signals:
    // The daemon's BoxesChanged: a box arrived or went away.
    void boxesChanged();
};
