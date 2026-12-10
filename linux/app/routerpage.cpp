// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// routerpage.cpp - see routerpage.h.

#include "routerpage.h"
#include "mainwindow.h"
#include "matrixwidget.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QComboBox>
#include <QLabel>
#include <QScrollArea>
#include <QMessageBox>
#include <QInputDialog>

#include "../../model/emusbk_model.h"
#include "../../engine/emusbk_limits.h"

static QString wide(const wchar_t* s) { return QString::fromWCharArray(s ? s : L""); }

RouterPage::RouterPage(MainWindow* win) : QWidget(win), m_win(win) {
    auto* outer = new QVBoxLayout(this);
    auto* bar   = new QHBoxLayout();

    auto* add = new QPushButton(QStringLiteral("Add endpoint"), this);
    m_endpoints = new QComboBox(this);
    m_endpoints->setMinimumWidth(160);
    auto* del = new QPushButton(QStringLiteral("Remove"), this);

    m_rate = new QComboBox(this);
    for (int i = 0; i < EMU_MIXER_RATE_COUNT; i++)
        m_rate->addItem(QStringLiteral("%1 Hz").arg(kMixerRates[i]), kMixerRates[i]);

    bar->addWidget(add);
    bar->addWidget(m_endpoints);
    bar->addWidget(del);
    bar->addStretch(1);
    bar->addWidget(new QLabel(QStringLiteral("Bus rate:"), this));
    bar->addWidget(m_rate);

    m_note = new QLabel(this);
    m_note->setWordWrap(true);

    auto* scroll = new QScrollArea(this);
    m_grid = new MatrixWidget(win, scroll);
    scroll->setWidget(m_grid);
    scroll->setWidgetResizable(false);

    outer->addLayout(bar);
    outer->addWidget(scroll, 1);
    outer->addWidget(m_note);

    connect(add, &QPushButton::clicked, this, &RouterPage::addVirtual);
    connect(del, &QPushButton::clicked, this, &RouterPage::removeVirtual);
    connect(m_rate, &QComboBox::currentIndexChanged, this, &RouterPage::busRateChanged);
    connect(m_grid, &MatrixWidget::routingEdited, this, [this] { hubChanged(); });

    rackChanged();
}

void RouterPage::refreshEndpointList() {
    const EmuModel* m = m_win->model();
    const QString had = m_endpoints->currentText();
    m_endpoints->clear();
    for (int i = 0; i < m->n_virtuals; i++)
        m_endpoints->addItem(wide(m->virtuals[i].name), m->virtuals[i].slot_idx);
    const int back = m_endpoints->findText(had);
    if (back >= 0) m_endpoints->setCurrentIndex(back);
}

void RouterPage::rackChanged() {
    refreshEndpointList();
    const int hz = MixerBusRateHz();
    for (int i = 0; i < m_rate->count(); i++) {
        if (m_rate->itemData(i).toInt() == hz) {
            QSignalBlocker b(m_rate);
            m_rate->setCurrentIndex(i);
            break;
        }
    }
    m_grid->relayout();
    hubChanged();
}

void RouterPage::hubChanged() {
    const EmuModel* m = m_win->model();
    if (!m->hub_valid) {
        m_note->setText(QStringLiteral(
            "The daemon is not answering, so nothing below is running yet. "
            "Routing edits are still saved and take effect when it starts."));
        return;
    }
    const QString dest = wide(m->hub.dest_all_names);
    m_note->setText(QStringLiteral(
        "Mix at %1 Hz · %2 of %3 members streaming · %4 capture rows "
        "· destination: %5")
        .arg(m->hub.bus_rate_hz)
        .arg(m->hub.n_streaming_members).arg(m->hub.n_members)
        .arg(m->hub.n_capture_active)
        .arg(dest.isEmpty() ? QStringLiteral("none") : dest));
    m_grid->update();
}

void RouterPage::addVirtual() {
    EmuModel* m = m_win->model();
    const int slot = FirstEmptyVirtualSlot();
    if (slot < 0) {
        QMessageBox::warning(this, QStringLiteral("No free slot"),
            QStringLiteral("Every endpoint slot is in use."));
        return;
    }
    wchar_t suggest[80] = L"";
    VirtualSuggestName(m, EMU_SLOT_VIRTUAL, suggest, sizeof(suggest) / sizeof(suggest[0]));

    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Add endpoint"),
        QStringLiteral("Name for the new endpoint:"), QLineEdit::Normal,
        wide(suggest), &ok).trimmed();
    if (!ok || name.isEmpty()) return;

    wchar_t wname[80] = L"";
    name.left(79).toWCharArray(wname);
    // The model says WHY a name is refused; showing "invalid" when it is
    // a duplicate, or a reserved word, sends the user round in circles.
    switch (VirtualNameCheck(m, wname)) {
    case EMU_NAME_OK: break;
    case EMU_NAME_EMPTY:
        QMessageBox::warning(this, QStringLiteral("Name"), QStringLiteral("The name is empty.")); return;
    case EMU_NAME_TOO_LONG:
        QMessageBox::warning(this, QStringLiteral("Name"), QStringLiteral("That name is too long.")); return;
    case EMU_NAME_BAD_CHAR:
        QMessageBox::warning(this, QStringLiteral("Name"),
            QStringLiteral("A name cannot contain \\ / \" & | ^ < > %% !.")); return;
    case EMU_NAME_RESERVED:
        QMessageBox::warning(this, QStringLiteral("Name"),
            QStringLiteral("That name is reserved for the mixer or a device.")); return;
    default:
        QMessageBox::warning(this, QStringLiteral("Name"),
            QStringLiteral("An endpoint is already called that.")); return;
    }

    if (!VirtualSlotWrite(slot, wname, EMU_SLOT_VIRTUAL)) {
        QMessageBox::warning(this, QStringLiteral("Add endpoint"),
            QStringLiteral("The endpoint could not be written to the settings store."));
        return;
    }
    if (m->hub_api.nudge) m->hub_api.nudge();
    m_win->reloadRack();
}

void RouterPage::removeVirtual() {
    EmuModel* m = m_win->model();
    if (m_endpoints->currentIndex() < 0) return;
    const QString name = m_endpoints->currentText();
    const int slot = m_endpoints->currentData().toInt();

    if (QMessageBox::question(this, QStringLiteral("Remove endpoint"),
            QStringLiteral("Remove “%1” and everything routed through it?").arg(name))
        != QMessageBox::Yes) return;

    wchar_t wname[80] = L"";
    name.left(79).toWCharArray(wname);
    // The routing, the strip and the sink mix are all keyed by the NAME:
    // purge them with the slot, or the next endpoint to take the name
    // inherits a stranger's fader and routes.
    VirtualPurgeRouting(wname);
    VirtualSlotDelete(slot);
    if (m->hub_api.nudge) m->hub_api.nudge();
    m_win->reloadRack();
}

void RouterPage::busRateChanged(int idx) {
    EmuModel* m = m_win->model();
    if (idx < 0) return;
    const DWORD hz = (DWORD)m_rate->itemData(idx).toInt();
    if (!MixerRateIsValid(hz) || (int)hz == MixerBusRateHz()) return;
    MixerRateSet(hz);
    if (m->hub_api.nudge) m->hub_api.nudge();
}
