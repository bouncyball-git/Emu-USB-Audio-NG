// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// mainwindow.cpp - see mainwindow.h.

#include "mainwindow.h"
#include "devicespage.h"
#include "routerpage.h"
#include "statuspage.h"

#include <QTabWidget>
#include <QLabel>
#include <QStatusBar>

#include <cstring>

MainWindow::MainWindow() {
    memset(&m_model, 0, sizeof(m_model));
    m_hub.install(&m_model);

    setWindowTitle(QStringLiteral("E-MU USB"));

    m_tabs    = new QTabWidget(this);
    m_devices = new DevicesPage(this);
    m_router  = new RouterPage(this);
    m_status  = new StatusPage(this);
    m_tabs->addTab(m_devices, QStringLiteral("Devices"));
    m_tabs->addTab(m_router,  QStringLiteral("Router"));
    m_tabs->addTab(m_status,  QStringLiteral("Status"));
    setCentralWidget(m_tabs);

    reloadRack();

    connect(&m_hub, &HubProxy::boxesChanged, this, &MainWindow::reloadRack);
    connect(&m_status_timer, &QTimer::timeout, this, &MainWindow::tickStatus);
    connect(&m_rack_timer,   &QTimer::timeout, this, &MainWindow::tickRack);
    m_status_timer.start(500);
    m_rack_timer.start(2000);
    tickStatus();

    resize(980, 640);
}

void MainWindow::reloadRack() {
    // Endpoints BEFORE devices: the matrix's row and column layout is
    // 1 + n_virtuals + n_devs, and the routing load resolves its keys
    // against both, so loading the cells with one of them stale would
    // put ticks in the wrong cells.
    VirtualsEnumerate(&m_model);
    DevicesEnumerate(&m_model);
    RoutingLoadAll(&m_model);
    if (m_devices) m_devices->rackChanged();
    if (m_router)  m_router->rackChanged();
    if (m_status)  m_status->refresh();
}

void MainWindow::tickStatus() {
    if (m_model.hub_api.get_status) {
        m_model.hub.struct_size = sizeof(m_model.hub);
        m_model.hub_valid = m_model.hub_api.get_status(&m_model.hub) ? 1 : 0;
    } else {
        m_model.hub_valid = 0;
    }
    if (m_router)  m_router->hubChanged();
    if (m_status)  m_status->refresh();
    if (m_devices) m_devices->hubChanged();

    statusBar()->showMessage(m_model.hub_valid
        ? QStringLiteral("hub: running, bus %1 Hz").arg(m_model.hub.bus_rate_hz)
        : QStringLiteral("hub: emusbk-hubd is not running "
                         "(systemctl --user start emusbk-hubd)"));
}

void MainWindow::tickRack() {
    // A device list that costs a sysfs walk, so not on the status tick.
    // Endpoints come with it: a preset or another app can add one at any
    // moment, and the matrix must grow a column when it does.
    const int had_devs = m_model.n_devs;
    const int had_virt = m_model.n_virtuals;
    VirtualsEnumerate(&m_model);
    DevicesEnumerate(&m_model);
    if (m_model.n_devs != had_devs || m_model.n_virtuals != had_virt) {
        RoutingLoadAll(&m_model);
        if (m_devices) m_devices->rackChanged();
        if (m_router)  m_router->rackChanged();
    } else if (m_devices) {
        m_devices->refreshValues();
    }
}
