// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// statuspage.h - the Status tab: what the hub and the daemon report.
//
// Everything here is read from the daemon, not computed: the hub's own
// snapshot (the same struct the Windows panel's status page shows) and
// the daemon's box list, which says what each box is actually running
// with and which direction, if any, it has handed over.

#pragma once

#include <QWidget>

class MainWindow;
class QPlainTextEdit;

class StatusPage : public QWidget {
    Q_OBJECT
public:
    explicit StatusPage(MainWindow* win);
    void refresh();

private:
    MainWindow*     m_win = nullptr;
    QPlainTextEdit* m_text = nullptr;
};
