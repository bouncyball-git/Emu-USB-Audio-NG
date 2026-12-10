// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// devicespage.cpp - see devicespage.h.

#include "devicespage.h"
#include "mainwindow.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QTableWidget>
#include <QHeaderView>
#include <QComboBox>
#include <QPushButton>
#include <QGroupBox>
#include <QLabel>
#include <QCheckBox>
#include <QMessageBox>
#include <QStandardItemModel>

#include "../../model/emusbk_model.h"
#include "../../engine/emusbk_settings.h"
#include "../../engine/emusbk_contract.h"

static QString wide(const wchar_t* s) { return QString::fromWCharArray(s ? s : L""); }

// The device's settings key: the model's own sanitiser, so the app and
// the daemon land on the same section of the store.
static void deviceKey(const wchar_t* instance, wchar_t* out, size_t cch) {
    wchar_t safe[128];
    SanitiseInstanceForKey(instance, safe, sizeof(safe) / sizeof(safe[0]));
    swprintf(out, cch, L"Software\\emusbk\\Devices\\%ls", safe);
}

static void writeDeviceDword(const wchar_t* instance, const wchar_t* name, DWORD v) {
    wchar_t key[240];
    deviceKey(instance, key, sizeof(key) / sizeof(key[0]));
    EmuSettingsSetDword(EMU_SETTINGS_USER, key, name, v);
}

DevicesPage::DevicesPage(MainWindow* win) : QWidget(win), m_win(win) {
    auto* outer = new QVBoxLayout(this);

    m_list = new QTableWidget(this);
    m_list->setColumnCount(6);
    m_list->setHorizontalHeaderLabels({ QStringLiteral("Device"), QStringLiteral("State"),
                                        QStringLiteral("Rate"), QStringLiteral("Buffer"),
                                        QStringLiteral("URBs"), QStringLiteral("Latency in / out") });
    m_list->horizontalHeader()->setStretchLastSection(true);
    m_list->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_list->verticalHeader()->setVisible(false);

    m_form = new QGroupBox(QStringLiteral("Settings for the selected device"), this);
    auto* form = new QFormLayout(m_form);

    m_rate = new QComboBox(m_form);
    for (int i = 0; i < EMU_MIXER_RATE_COUNT; i++)
        m_rate->addItem(QStringLiteral("%1 Hz").arg(kMixerRates[i]), kMixerRates[i]);
    m_buffer = new QComboBox(m_form);
    for (int f : { 64, 128, 192, 256, 384, 512, 768, 1024 })
        m_buffer->addItem(QString::number(f), f);
    m_urbs = new QComboBox(m_form);
    for (int u : { 2, 4, 6, 8, 12, 16, 24, 32 })
        m_urbs->addItem(QString::number(u), u);
    m_poll = new QComboBox(m_form);
    m_poll->addItem(QStringLiteral("0.5 ms"), 500);
    m_poll->addItem(QStringLiteral("1 ms"),   1000);
    m_channels = new QComboBox(m_form);
    m_channels->addItem(QStringLiteral("2 (analog)"), 2);
    m_channels->addItem(QStringLiteral("4 (analog + S/PDIF)"), 4);
    m_headphone = new QComboBox(m_form);
    m_headphone->addItem(QStringLiteral("Main Out 1/2"), 0);
    m_headphone->addItem(QStringLiteral("Aux 3/4"), 1);
    m_clock = new QComboBox(m_form);
    m_clock->addItem(QStringLiteral("Internal"), 0);
    m_clock->addItem(QStringLiteral("S/PDIF in"), 1);
    m_spdif = new QComboBox(m_form);
    m_spdif->addItem(QStringLiteral("S/PDIF (consumer)"), 0);
    m_spdif->addItem(QStringLiteral("AES PRO"), 1);
    m_limiter = new QCheckBox(QStringLiteral("Analog soft limiter"), m_form);
    m_poll_note = new QLabel(m_form);
    m_poll_note->setWordWrap(true);
    m_latency = new QLabel(m_form);
    m_firmware = new QLabel(m_form);

    form->addRow(QStringLiteral("Sample rate"),    m_rate);
    form->addRow(QStringLiteral("Buffer (frames)"), m_buffer);
    form->addRow(QStringLiteral("URBs in flight"), m_urbs);
    form->addRow(QStringLiteral("USB poll"),       m_poll);
    form->addRow(QString(),                        m_poll_note);
    form->addRow(QStringLiteral("Output channels"), m_channels);
    form->addRow(QStringLiteral("Headphones"),     m_headphone);
    form->addRow(QStringLiteral("Clock source"),   m_clock);
    form->addRow(QStringLiteral("S/PDIF format"),  m_spdif);
    form->addRow(QString(),                        m_limiter);
    form->addRow(QStringLiteral("Latency"),        m_latency);
    form->addRow(QStringLiteral("Firmware"),       m_firmware);

    auto* buttons = new QHBoxLayout();
    m_apply   = new QPushButton(QStringLiteral("Save"), m_form);
    m_restart = new QPushButton(QStringLiteral("Restart this box"), m_form);
    buttons->addStretch(1);
    buttons->addWidget(m_apply);
    buttons->addWidget(m_restart);
    form->addRow(buttons);

    outer->addWidget(m_list, 1);
    outer->addWidget(m_form);

    connect(m_list, &QTableWidget::itemSelectionChanged, this, &DevicesPage::selectionChanged);
    connect(m_apply, &QPushButton::clicked, this, &DevicesPage::applySettings);
    connect(m_restart, &QPushButton::clicked, this, &DevicesPage::restartBox);

    rackChanged();
}

int DevicesPage::selectedDevice() const {
    const int r = m_list->currentRow();
    return (r >= 0 && r < m_win->model()->n_devs) ? r : -1;
}

void DevicesPage::rackChanged() {
    const EmuModel* m = m_win->model();
    const int sel = m_list->currentRow();
    m_list->setRowCount(m->n_devs);
    for (int i = 0; i < m->n_devs; i++) {
        m_list->setItem(i, 0, new QTableWidgetItem(
            QString::fromLatin1(m->devs[i].family_name)));
    }
    if (sel >= 0 && sel < m->n_devs) m_list->selectRow(sel);
    else if (m->n_devs > 0 && m_list->currentRow() < 0) m_list->selectRow(0);
    refreshValues();
}

void DevicesPage::refreshValues() {
    const EmuModel* m = m_win->model();
    if (m_list->rowCount() != m->n_devs) { rackChanged(); return; }

    for (int i = 0; i < m->n_devs; i++) {
        const wchar_t* inst = m->devs[i].instance_id;
        const long rate = IdleDefaultRate(inst);
        const long buf  = IdleDefaultBuffer(inst);
        const long urbs = IdleDefaultUrbs(inst);
        const QString state = m->dev_present[i]
            ? (m->dev_aggregated[i] ? QStringLiteral("in an aggregate")
                                    : QStringLiteral("connected"))
            : QStringLiteral("not connected");
        m_list->setItem(i, 1, new QTableWidgetItem(state));
        m_list->setItem(i, 2, new QTableWidgetItem(QStringLiteral("%1 Hz").arg(rate)));
        m_list->setItem(i, 3, new QTableWidgetItem(QString::number(buf)));
        m_list->setItem(i, 4, new QTableWidgetItem(QString::number(urbs)));
        const int  alts_1ms = IdleStreamsOn1ms(inst, rate);
        const long cal      = IdleLatencyCal(inst, rate, alts_1ms);
        m_list->setItem(i, 5, new QTableWidgetItem(QStringLiteral("%1 / %2 ms")
            .arg(InLatencyMsForDisplay(m->devs[i].pid, rate, alts_1ms, cal, buf, urbs), 0, 'f', 1)
            .arg(OutLatencyMsForDisplay(m->devs[i].pid, rate, alts_1ms, cal, buf, urbs), 0, 'f', 1)));
    }
    m_list->resizeColumnsToContents();
    m_list->horizontalHeader()->setStretchLastSection(true);
}

void DevicesPage::hubChanged() { /* the list shows settings, not hub state, for now */ }

void DevicesPage::selectionChanged() { loadSelectedIntoForm(); }

void DevicesPage::loadSelectedIntoForm() {
    const EmuModel* m = m_win->model();
    const int i = selectedDevice();
    m_form->setEnabled(i >= 0);
    if (i < 0) return;
    const wchar_t* inst = m->devs[i].instance_id;

    auto pick = [](QComboBox* c, int value) {
        const int at = c->findData(value);
        QSignalBlocker b(c);
        if (at >= 0) c->setCurrentIndex(at);
    };
    DWORD v = 0;
    const int rate = (int)IdleDefaultRate(inst);
    pick(m_rate,   rate);
    pick(m_buffer, (int)IdleDefaultBuffer(inst));
    pick(m_urbs,   (int)IdleDefaultUrbs(inst));
    pick(m_poll,   ReadDeviceDword(inst, L"UsbPollModeUs", &v) ? (int)v : 500);
    const int channels = ReadDeviceDword(inst, L"OutputChannels", &v) ? (int)v : 2;
    pick(m_channels, channels);
    pick(m_headphone, ReadDeviceDword(inst, L"HeadphoneSource", &v) ? (int)v : 0);
    pick(m_clock,     ReadDeviceDword(inst, L"ClockSource", &v) ? (int)v : 0);
    pick(m_spdif,     ReadDeviceDword(inst, L"SpdifFormat", &v) ? (int)v : 0);
    m_limiter->setChecked(ReadDeviceDword(inst, L"SoftLimit", &v) && v);

    // WHICH CONTROLS THIS MODEL HAS, from the contract's table - the same
    // one the Windows panel's settings page is built from, so neither panel
    // offers a control the box has not got.
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(m->devs[i].pid);
    m_headphone->setVisible(caps && caps->supports_hp_source);
    m_clock->setVisible(caps && caps->supports_multi_clock);
    m_spdif->setVisible(caps && caps->supports_spdif_format);
    m_limiter->setVisible(caps && caps->supports_soft_limit);
    m_channels->setEnabled(caps && caps->supports_4ch);

    // The headphone source and the S/PDIF format describe channels 3-4,
    // so they only mean anything in four-channel mode - the contract's
    // rule, the same one the ASIO dialog greys by. Put back to the
    // default when they do not apply, so the stored value never
    // describes a mode the box is not in.
    if (!EmuHpSourceApplies(caps, channels)) {
        QSignalBlocker b(m_headphone);
        m_headphone->setCurrentIndex(0);        // Main Out 1/2
    }
    if (!EmuSpdifFormatApplies(caps, channels)) {
        QSignalBlocker b(m_spdif);
        m_spdif->setCurrentIndex(0);            // consumer S/PDIF
    }
    m_headphone->setEnabled(EmuHpSourceApplies(caps, channels) != 0);
    m_spdif->setEnabled(EmuSpdifFormatApplies(caps, channels) != 0);

    // The four-channel mode exists only up to 96 kHz: above it there is
    // no four-channel alt at all, so the request would come back stereo.
    const int fourth = m_channels->findData(4);
    if (fourth >= 0) {
        auto* item = qobject_cast<QStandardItemModel*>(m_channels->model())->item(fourth);
        if (item) item->setEnabled(rate <= 96000);
    }

    // The poll choice, by the contract's rules rather than this page's.
    // Two of them: the rate and channel count can leave 1 ms impossible
    // (EmuForcesHs3), and the 0204 at a fractional rate must PLAY on the
    // 1 ms alt while it also captures, which under this daemon it always
    // does (EmuHs3StallsCapture). In both cases the control shows what
    // will actually run and stops offering a choice that has none.
    const bool forced_hs3 = EmuForcesHs3(rate, channels) != 0;
    const bool duplex_1ms = EmuHs3StallsCapture(m->devs[i].pid, rate) != 0;
    if (forced_hs3) {
        pick(m_poll, 500);
        m_poll->setEnabled(false);
        m_poll_note->setText(QStringLiteral(
            "%1 kHz with %2 channels needs more than one millisecond's worth of "
            "data per transaction, so only the 0.5 ms form exists.")
            .arg(rate / 1000.0, 0, 'f', 1).arg(channels));
    } else if (duplex_1ms) {
        pick(m_poll, 1000);
        m_poll->setEnabled(false);
        m_poll_note->setText(QStringLiteral(
            "This box stops capturing when it plays on the 0.5 ms form at a "
            "fractional rate, and the daemon runs both directions, so playback "
            "uses 1 ms here. The capture stays on 0.5 ms."));
    } else {
        m_poll->setEnabled(true);
        m_poll_note->clear();
    }

    const long idle_rate = IdleDefaultRate(inst);
    const int  alts_1ms  = IdleStreamsOn1ms(inst, idle_rate);
    const long cal       = IdleLatencyCal(inst, idle_rate, alts_1ms);
    m_latency->setText(QStringLiteral("%1 ms in / %2 ms out at these settings")
        .arg(InLatencyMsForDisplay(m->devs[i].pid, idle_rate, alts_1ms, cal,
                                   IdleDefaultBuffer(inst), IdleDefaultUrbs(inst)), 0, 'f', 1)
        .arg(OutLatencyMsForDisplay(m->devs[i].pid, idle_rate, alts_1ms, cal,
                                    IdleDefaultBuffer(inst), IdleDefaultUrbs(inst)), 0, 'f', 1));

    // The box's own firmware. The daemon reads it once when the box
    // appears and hands it over with the rest of the box's state, so a
    // remembered device that is not plugged in simply has none - this
    // page never goes to the wire itself.
    QString fw;
    wchar_t hwkey[40] = L"";
    DevHwKey(m, i, hwkey, sizeof(hwkey) / sizeof(hwkey[0]));
    const QString want = wide(hwkey);
    for (const HubBox& hb : m_win->hub()->listBoxes()) {
        if (hb.key.compare(want, Qt::CaseInsensitive) == 0) { fw = hb.firmware; break; }
    }
    m_firmware->setText(fw.isEmpty() ? QStringLiteral("-") : fw);
}

void DevicesPage::applySettings() {
    EmuModel* m = m_win->model();
    const int i = selectedDevice();
    if (i < 0) return;
    const wchar_t* inst = m->devs[i].instance_id;

    writeDeviceDword(inst, L"SampleRate",            (DWORD)m_rate->currentData().toInt());
    writeDeviceDword(inst, L"PreferredBufferFrames", (DWORD)m_buffer->currentData().toInt());
    writeDeviceDword(inst, L"UrbsInFlight",          (DWORD)m_urbs->currentData().toInt());
    writeDeviceDword(inst, L"UsbPollModeUs",         (DWORD)m_poll->currentData().toInt());
    writeDeviceDword(inst, L"OutputChannels",        (DWORD)m_channels->currentData().toInt());

    // Only what this model actually has: writing a control the box has
    // not got would leave a value in the store that the daemon would try
    // to send, and a STALL is how this firmware says "no such control".
    const EmuDeviceCaps* caps = EmuDeviceCapsForPid(m->devs[i].pid);
    if (caps && caps->supports_hp_source)
        writeDeviceDword(inst, L"HeadphoneSource", (DWORD)m_headphone->currentData().toInt());
    if (caps && caps->supports_multi_clock)
        writeDeviceDword(inst, L"ClockSource",     (DWORD)m_clock->currentData().toInt());
    if (caps && caps->supports_spdif_format)
        writeDeviceDword(inst, L"SpdifFormat",     (DWORD)m_spdif->currentData().toInt());
    if (caps && caps->supports_soft_limit)
        writeDeviceDword(inst, L"SoftLimit",       m_limiter->isChecked() ? 1u : 0u);

    if (m->hub_api.nudge) m->hub_api.nudge();
    refreshValues();
    loadSelectedIntoForm();
}

void DevicesPage::restartBox() {
    EmuModel* m = m_win->model();
    const int i = selectedDevice();
    if (i < 0) return;
    wchar_t key[40] = L"";
    DevHwKey(m, i, key, sizeof(key) / sizeof(key[0]));

    const int rc = m_win->hub()->restartBox(wide(key));
    if (rc == 0) return;                       // done; the audio blinked
    QMessageBox::information(this, QStringLiteral("Restart"),
        rc == -2 ? QStringLiteral("The box is busy: one of its directions is with "
                                  "another client. It restarts when that ends.")
                 : QStringLiteral("The daemon did not restart that box "
                                  "(is emusbk-hubd running?)."));
}
