// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// mainwindow.h - emusbk-panel: the Windows panel's pages over EmuModel.
//
// The app owns ONE EmuModel and every page reads it; nothing here opens
// a device or touches the audio path. A change is a settings write that
// the daemon's watch picks up, followed by a Nudge so it acts now
// instead of on its next tick - the same contract the Windows panel has
// with the hub inside it.
//
// Two ticks, for the two costs: the RACK (devices and endpoints, a
// sysfs walk and a store read) every two seconds and whenever the daemon
// says a box arrived, and the hub's STATUS (one D-Bus call) twice a
// second, which is what the router's tinting and the status page read.

#pragma once

#include <QMainWindow>
#include <QTimer>

#include "hubproxy.h"
#include "../../model/emusbk_model.h"

class QTabWidget;
class DevicesPage;
class RouterPage;
class StatusPage;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow();

    EmuModel*       model()      { return &m_model; }
    const HubProxy* hub() const  { return &m_hub; }
    HubProxy*       hub()        { return &m_hub; }

    // Re-read the rack (devices, endpoints, routing) and repaint every
    // page. Anything that creates, deletes or renames an endpoint calls
    // this rather than patching one page's idea of the world.
    void reloadRack();

private slots:
    void tickStatus();
    void tickRack();

private:
    EmuModel     m_model;
    HubProxy     m_hub;
    QTabWidget*  m_tabs    = nullptr;
    DevicesPage* m_devices = nullptr;
    RouterPage*  m_router  = nullptr;
    StatusPage*  m_status  = nullptr;
    QTimer       m_status_timer;
    QTimer       m_rack_timer;
};
