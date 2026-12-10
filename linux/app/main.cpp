// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// main.cpp - emusbk-panel, the Qt 6 control app (docs/linux-plan.md
// item 6).
//
// It owns no hardware and no audio: the daemon does. Everything this
// process does is read the model's stores, draw them, and write a
// setting back - the Windows panel's shape minus the hub, which lives
// in emusbk-hubd here and is reached over D-Bus.

#include <QApplication>
#include <QTextStream>

#include "mainwindow.h"
#include "../../model/emusbk_model.h"

static QString wide(const wchar_t* s) { return QString::fromWCharArray(s ? s : L""); }

// --dump: everything the app would draw, as text, and exit. What a user
// can paste into a report, and the only way to see the model's answers
// on a machine with no screen (the app itself is the thing under test,
// so a separate probe would prove something else).
static int dumpModel() {
    QTextStream out(stdout);
    EmuModel m;
    HubProxy hub;
    memset(&m, 0, sizeof(m));
    hub.install(&m);
    VirtualsEnumerate(&m);
    DevicesEnumerate(&m);
    RoutingLoadAll(&m);
    m.hub.struct_size = sizeof(m.hub);
    m.hub_valid = m.hub_api.get_status(&m.hub) ? 1 : 0;

    out << "devices (" << m.n_devs << ", " << m.n_devs_present << " present)\n";
    for (int i = 0; i < m.n_devs; i++) {
        wchar_t key[40] = L"";
        DevHwKey(&m, i, key, sizeof(key) / sizeof(key[0]));
        out << "  " << QString::fromLatin1(m.devs[i].family_name)
            << "  " << wide(key)
            << "  " << (m.dev_present[i] ? "connected" : "absent")
            << "  " << IdleDefaultRate(m.devs[i].instance_id) << " Hz"
            << "  " << IdleDefaultBuffer(m.devs[i].instance_id) << " frames\n";
    }
    out << "endpoints (" << m.n_virtuals << ")\n";
    for (int i = 0; i < m.n_virtuals; i++)
        out << "  slot " << m.virtuals[i].slot_idx << "  " << wide(m.virtuals[i].name) << "\n";

    out << "matrix " << MatrixRowCount(&m) << " x " << MatrixColCount(&m) << ", routed cells:\n";
    for (int r = 0; r < MatrixRowCount(&m); r++) {
        for (int c = 0; c < MatrixColCount(&m); c++) {
            if (!m.routing[r][c]) continue;
            wchar_t rn[128] = L"", cn[128] = L"";
            MatrixRowHeaderText(&m, r, rn, 128);
            MatrixColHeaderText(&m, c, cn, 128);
            out << "  " << wide(rn) << " -> " << wide(cn)
                << (m.routing[r][c] == 2 ? "  (held: rate clash)" : "") << "\n";
        }
    }
    out << "hub: " << (m.hub_valid ? "running" : "not answering");
    if (m.hub_valid) out << ", bus " << m.hub.bus_rate_hz << " Hz, "
                        << m.hub.n_members << " members, "
                        << m.hub.n_capture_active << " capture rows";
    out << "\n";
    for (const HubBox& b : hub.listBoxes())
        out << "box " << b.name << " (" << b.port << ") " << b.rate_hz << " Hz, "
            << b.quantum << " frames, " << (b.prefer_1ms ? "1 ms" : "0.5 ms") << "\n";
    return 0;
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        if (qstrcmp(argv[i], "--dump") == 0) {
            QCoreApplication core(argc, argv);   // a bus connection, no GUI
            return dumpModel();
        }
    }
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("emusbk-panel"));
    QApplication::setApplicationDisplayName(QStringLiteral("E-MU USB"));
    QApplication::setDesktopFileName(QStringLiteral("emusbk-panel"));

    MainWindow w;
    w.show();
    return app.exec();
}
