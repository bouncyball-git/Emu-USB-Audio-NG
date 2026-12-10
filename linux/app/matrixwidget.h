// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// matrixwidget.h - the routing matrix, drawn.
//
// Rows are sources, columns are destinations, and the layout is the
// model's (emusbk_model.h): row 0 / col 0 are the mixer, then the
// virtual endpoints, then the hardware, then the aggregates. Every rule
// lives in the model - which cells are legal (MatrixCellForbidden), what
// a click does (MatrixApplyClick, including the single-source eviction),
// which cells would close a loop (MatrixCellCycleKind) - so this widget
// only decides what a state LOOKS like.
//
// Custom-painted rather than a QTableWidget: the cells are square, the
// column headers are rotated, and the tick is a shape rather than a
// string, none of which a table view gives without fighting it.

#pragma once

#include <QWidget>

struct EmuModel;
class MainWindow;

class MatrixWidget : public QWidget {
    Q_OBJECT
public:
    explicit MatrixWidget(MainWindow* win, QWidget* parent = nullptr);

    // The rack changed shape: re-measure and repaint.
    void relayout();

    QSize sizeHint() const override;

signals:
    // A cell was clicked and the model wrote it: whoever shows the
    // consequences (the status bar, the device page) should refresh.
    void routingEdited();

protected:
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void leaveEvent(QEvent*) override;

private:
    struct Cell { int row = -1; int col = -1; };
    Cell   cellAt(const QPoint& p) const;
    QRect  cellRect(int row, int col) const;
    void   measure();

    MainWindow* m_win  = nullptr;
    int m_cell   = 26;      // square, device pixels
    int m_rowhdr = 120;     // width of the row-name column
    int m_colhdr = 120;     // height of the rotated column names
    Cell m_hot;
};
