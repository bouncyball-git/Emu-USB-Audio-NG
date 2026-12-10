// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// devicespage.h - the Devices tab: every box, and the settings the
// daemon opens it with.
//
// The same eleven per-device values the Windows ASIO dialog owns, in the
// same keys (`Software\emusbk\Devices\<id>`), because the daemon reads
// exactly those. Engine settings - rate, buffer, channels, URBs, poll
// mode - take effect when the box is next opened, so the page offers the
// restart that does it (D-Bus RestartBox) rather than pretending the
// change is live. Box controls - the headphone source, the limiter - go
// to the wire within a second of the write, which is the daemon's own
// settings tick.

#pragma once

#include <QWidget>

class MainWindow;
class QTableWidget;
class QComboBox;
class QPushButton;
class QGroupBox;
class QLabel;
class QCheckBox;

class DevicesPage : public QWidget {
    Q_OBJECT
public:
    explicit DevicesPage(MainWindow* win);

    void rackChanged();      // the device list changed shape
    void refreshValues();    // same devices, fresh numbers
    void hubChanged();       // a fresh hub snapshot

private slots:
    void selectionChanged();
    void applySettings();
    void restartBox();

private:
    int  selectedDevice() const;
    void loadSelectedIntoForm();

    MainWindow*   m_win = nullptr;
    QTableWidget* m_list = nullptr;
    QGroupBox*    m_form = nullptr;
    QComboBox*    m_rate = nullptr;
    QComboBox*    m_buffer = nullptr;
    QComboBox*    m_urbs = nullptr;
    QComboBox*    m_poll = nullptr;
    QComboBox*    m_channels = nullptr;
    // The vendor controls, each shown only where the model has it
    // (EMUSBK_DEVICE_CAPS in the contract, the same table the Windows
    // panel's settings page is built from).
    QComboBox*    m_headphone = nullptr;   // 0204
    QComboBox*    m_clock = nullptr;       // 0404
    QComboBox*    m_spdif = nullptr;       // 0404
    QCheckBox*    m_limiter = nullptr;     // 0404
    QLabel*       m_poll_note = nullptr;
    QPushButton*  m_apply = nullptr;
    QPushButton*  m_restart = nullptr;
    QLabel*       m_latency = nullptr;
    // The box's own firmware, as the daemon read it once when the box
    // appeared. A readout, never a setting - see engine/emusbk_fwinfo.h.
    QLabel*       m_firmware = nullptr;
};
