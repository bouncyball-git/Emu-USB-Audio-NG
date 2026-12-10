// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// routerpage.h - the Router tab: the matrix, and the endpoints it is
// made of.
//
// Creating and deleting a virtual endpoint is a slot-table write plus a
// purge of everything keyed by its name (the routing cells, the mixer
// strip, the sink mix) - all of it in the model, because a name that
// survives in one store and not another is a route that half exists.
// On Windows the slot table is HKLM and the panel shells out elevated;
// on Linux it is the same settings file the daemon reads, so the app
// writes it directly (VirtualSlotWrite / VirtualSlotDelete).

#pragma once

#include <QWidget>

class MainWindow;
class MatrixWidget;
class QComboBox;
class QLabel;

class RouterPage : public QWidget {
    Q_OBJECT
public:
    explicit RouterPage(MainWindow* win);

    void rackChanged();     // devices or endpoints appeared / went
    void hubChanged();      // a fresh hub snapshot

private slots:
    void addVirtual();
    void removeVirtual();
    void busRateChanged(int idx);

private:
    void refreshEndpointList();

    MainWindow*   m_win   = nullptr;
    MatrixWidget* m_grid  = nullptr;
    QComboBox*    m_endpoints = nullptr;
    QComboBox*    m_rate  = nullptr;
    QLabel*       m_note  = nullptr;
};
