// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// statuspage.cpp - see statuspage.h.

#include "statuspage.h"
#include "mainwindow.h"

#include <QVBoxLayout>
#include <QPlainTextEdit>
#include <QFontDatabase>
#include <QScrollBar>

#include "../../model/emusbk_model.h"
#include "../../model/emusbk_status_view.h"   // the report's shared wording

static QString wide(const wchar_t* s) { return QString::fromWCharArray(s ? s : L""); }

StatusPage::StatusPage(MainWindow* win) : QWidget(win), m_win(win) {
    auto* outer = new QVBoxLayout(this);
    m_text = new QPlainTextEdit(this);
    m_text->setReadOnly(true);
    m_text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    outer->addWidget(m_text);
}

void StatusPage::refresh() {
    const EmuModel* m = m_win->model();
    QString s;

    const QString ver = m_win->hub()->version();
    if (!m->hub_valid) {
        s += QStringLiteral("emusbk-hubd is not answering on the session bus.\n\n"
                            "  systemctl --user start emusbk-hubd\n"
                            "or run ./linux/build/emusbk-hubd from the build tree.\n");
        // Keep the caret where the reader left it: this repaints twice a
        // second, and a view that jumps cannot be read.
        const int at = m_text->verticalScrollBar()->value();
        m_text->setPlainText(s);
        m_text->verticalScrollBar()->setValue(at);
        return;
    }

    const EmusbkHubStatus& h = m->hub;
    s += QStringLiteral("hub %1\n").arg(ver.isEmpty() ? QStringLiteral("running") : ver);
    // Audio threads without real-time scheduling: only when not zero, in the
    // shared unit's words - the same rule and text as the Windows pane
    // (docs/windows-hubd-plan.md, step 7).
    {
        wchar_t nrt[200];
        if (EmuStatusNotRealtimeText(h.audio_threads_not_rt, nrt,
                                     sizeof(nrt) / sizeof(nrt[0]))) {
            s += QStringLiteral("  PROBLEM  %1\n").arg(wide(nrt));
        }
    }
    s += QStringLiteral("  bus rate         %1 Hz\n").arg(h.bus_rate_hz);
    s += QStringLiteral("  mixer            %1\n").arg(h.mixer_active ? "active" : "no destination");
    s += QStringLiteral("  destination      %1  [%2]\n")
            .arg(wide(h.dest_all_names), wide(h.dest_all_keys));
    s += QStringLiteral("  members          %1 configured, %2 live, %3 streaming\n")
            .arg(h.n_members).arg(h.n_live_members).arg(h.n_streaming_members);
    s += QStringLiteral("  capture rows     %1 configured, %2 running\n")
            .arg(h.n_capture_routes).arg(h.n_capture_active);
    s += QStringLiteral("  pump             %1 (state %2)\n")
            .arg(h.pump_running ? "running" : "idle").arg(h.pump_state);
    if (h.n_dests > 1) {
        s += QStringLiteral("  multi-dest       %1 of %2 running, drift %3 ppm, %4\n")
                .arg(h.n_dests_running).arg(h.n_dests).arg(h.dest_max_drift_ppm)
                .arg(h.dest_sync_converged ? "converged"
                   : h.dest_sync_locked    ? "locked, still filling" : "NOT corrected");
        s += QStringLiteral("  backlog          %1 of %2 frames\n")
                .arg(h.dest_min_backlog).arg(h.dest_backlog_target);
    }
    s += QStringLiteral("  underruns        %1 member, %2 destination\n")
            .arg(h.underruns).arg(h.dest_underruns);
    s += QStringLiteral("  URB errors       %1\n").arg(h.dest_urb_errors);

    const QVector<HubBox> boxes = m_win->hub()->listBoxes();
    s += QStringLiteral("\nboxes the daemon runs (%1)\n").arg(boxes.size());
    for (const HubBox& b : boxes) {
        s += QStringLiteral("  %1  %2  %3 Hz  %4 frames  %5 URBs  %6\n")
                .arg(b.name, -14).arg(b.port, -5).arg(b.rate_hz)
                .arg(b.quantum).arg(b.urbs)
                .arg(b.prefer_1ms ? "1 ms" : "0.5 ms");
        QStringList notes;
        if (b.out_yielded)    notes << QStringLiteral("playback handed over");
        if (b.in_yielded)     notes << QStringLiteral("capture handed over");
        if (b.settings_stale) notes << QStringLiteral("settings changed - restart to apply");
        if (!notes.isEmpty())
            s += QStringLiteral("      %1\n").arg(notes.join(QStringLiteral(", ")));
    }

    const int at = m_text->verticalScrollBar()->value();
    m_text->setPlainText(s);
    m_text->verticalScrollBar()->setValue(at);
}
