// Copyright (C) 2026 bouncyball
// Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
// SPDX-License-Identifier: GPL-3.0-or-later

// matrixwidget.cpp - see matrixwidget.h.

#include "matrixwidget.h"
#include "mainwindow.h"

#include <QPainter>
#include <QMouseEvent>
#include <QFontMetrics>
#include <QToolTip>

#include "../../model/emusbk_model.h"

static QString wide(const wchar_t* s) { return QString::fromWCharArray(s ? s : L""); }

static QString rowName(const EmuModel* m, int r) {
    wchar_t buf[128] = L"";
    MatrixRowHeaderText(m, r, buf, sizeof(buf) / sizeof(buf[0]));
    return wide(buf);
}
static QString colName(const EmuModel* m, int c) {
    wchar_t buf[128] = L"";
    MatrixColHeaderText(m, c, buf, sizeof(buf) / sizeof(buf[0]));
    return wide(buf);
}

MatrixWidget::MatrixWidget(MainWindow* win, QWidget* parent)
    : QWidget(parent), m_win(win) {
    setMouseTracking(true);
    setMinimumSize(200, 120);
}

void MatrixWidget::measure() {
    const EmuModel* m = m_win->model();
    const QFontMetrics fm(font());
    const int rows = MatrixRowCount(m), cols = MatrixColCount(m);

    m_cell = qMax(22, fm.height() + 10);
    int w = 90, h = 90;
    for (int r = 0; r < rows; r++) w = qMax(w, fm.horizontalAdvance(rowName(m, r)) + 16);
    for (int c = 0; c < cols; c++) h = qMax(h, fm.horizontalAdvance(colName(m, c)) + 16);
    m_rowhdr = qMin(w, 260);
    m_colhdr = qMin(h, 260);
}

void MatrixWidget::relayout() {
    measure();
    updateGeometry();
    update();
}

QSize MatrixWidget::sizeHint() const {
    const EmuModel* m = m_win->model();
    return QSize(m_rowhdr + MatrixColCount(m) * m_cell + 2,
                 m_colhdr + MatrixRowCount(m) * m_cell + 2);
}

QRect MatrixWidget::cellRect(int row, int col) const {
    return QRect(m_rowhdr + col * m_cell, m_colhdr + row * m_cell, m_cell, m_cell);
}

MatrixWidget::Cell MatrixWidget::cellAt(const QPoint& p) const {
    const EmuModel* m = m_win->model();
    Cell c;
    if (p.x() < m_rowhdr || p.y() < m_colhdr) return c;
    const int col = (p.x() - m_rowhdr) / m_cell;
    const int row = (p.y() - m_colhdr) / m_cell;
    if (row < 0 || row >= MatrixRowCount(m)) return c;
    if (col < 0 || col >= MatrixColCount(m)) return c;
    c.row = row; c.col = col;
    return c;
}

void MatrixWidget::paintEvent(QPaintEvent*) {
    const EmuModel* m = m_win->model();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.fillRect(rect(), palette().base());

    const int rows = MatrixRowCount(m), cols = MatrixColCount(m);
    const QColor line    = palette().mid().color();
    const QColor faint   = palette().alternateBase().color();
    const QColor ink     = palette().text().color();
    const QColor on      = QColor(0x2A, 0x7A, 0xD9);
    const QColor held    = QColor(0xE0, 0xA1, 0x2B);   // ticked but suspended
    const QColor dead    = palette().window().color();

    // The mixer's row and column get a tint of their own: everything in
    // the matrix is either an endpoint or the mixer, and the mixer is
    // the one row and column that is not a piece of the user's rack.
    p.fillRect(QRect(m_rowhdr, m_colhdr, cols * m_cell, m_cell), faint);
    p.fillRect(QRect(m_rowhdr, m_colhdr, m_cell, rows * m_cell), faint);

    // Row names, right-aligned against the grid.
    p.setPen(ink);
    for (int r = 0; r < rows; r++) {
        const QRect t(0, m_colhdr + r * m_cell, m_rowhdr - 6, m_cell);
        p.drawText(t, Qt::AlignVCenter | Qt::AlignRight, rowName(m, r));
    }
    // Column names, rotated up.
    for (int c = 0; c < cols; c++) {
        p.save();
        p.translate(m_rowhdr + c * m_cell + m_cell / 2, m_colhdr - 6);
        p.rotate(-90);
        p.drawText(QRect(0, -m_cell / 2, m_colhdr - 6, m_cell),
                   Qt::AlignVCenter | Qt::AlignLeft, colName(m, c));
        p.restore();
    }

    // A column the hub is streaming the mix to: that device is claimed
    // while the cell is ticked, and no other app can open it. The model
    // decides which columns those are (MatrixColHubOwned), so this tint
    // and the Windows panel's mark the same set.
    for (int c = 0; c < cols; c++) {
        if (!MatrixColHubOwned(m, c)) continue;
        p.fillRect(QRect(m_rowhdr + c * m_cell, m_colhdr, m_cell, rows * m_cell),
                   QColor(on.red(), on.green(), on.blue(), 22));
    }

    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            const QRect cr = cellRect(r, c).adjusted(0, 0, -1, -1);
            // EMPTY SPACE, not a grey box: the hardware quadrant is most
            // of the grid, and a wall of grey boxes reads as "broken"
            // rather than "not a place a route can go". Same split the
            // Windows matrix draws, from the same predicate.
            if (MatrixCellAbsentNv(r, c, m->n_virtuals)) continue;
            if (MatrixCellForbidden(m, r, c)) {
                p.fillRect(cr, dead);
                continue;
            }
            // A cell that would close a routing loop is inert: the model
            // refuses the click, so it must not look clickable.
            const int cyc = MatrixCellCycleKind(const_cast<EmuModel*>(m), r, c);
            if (cyc && !m->routing[r][c]) {
                p.setPen(QPen(line, 1, Qt::DotLine));
                p.drawRect(cr);
                continue;
            }
            p.setPen(line);
            p.drawRect(cr);
            const int st = m->routing[r][c];
            if (st) {
                const QRect dot = cr.adjusted(5, 5, -5, -5);
                p.setBrush(st == 2 ? held : on);
                p.setPen(Qt::NoPen);
                p.drawEllipse(dot);
                p.setBrush(Qt::NoBrush);
            } else if (m_hot.row == r && m_hot.col == c) {
                p.setPen(Qt::NoPen);
                p.setBrush(QColor(on.red(), on.green(), on.blue(), 48));
                p.drawRect(cr.adjusted(1, 1, -1, -1));
                p.setBrush(Qt::NoBrush);
            }
        }
    }

    // The hovered cell's cross-hair: with a wide grid, which row and
    // column a cell belongs to is the thing that is hard to see.
    if (m_hot.row >= 0) {
        p.setPen(QPen(on, 1, Qt::DotLine));
        const QRect cr = cellRect(m_hot.row, m_hot.col);
        p.drawLine(0, cr.top(), cr.left(), cr.top());
        p.drawLine(cr.left(), 0, cr.left(), cr.top());
    }
}

void MatrixWidget::mousePressEvent(QMouseEvent* e) {
    EmuModel* m = m_win->model();
    const Cell c = cellAt(e->pos());
    if (c.row < 0 || e->button() != Qt::LeftButton) return;
    if (MatrixCellForbidden(m, c.row, c.col)) return;
    if (MatrixCellAbsentNv(c.row, c.col, m->n_virtuals)) return;

    // The model owns the rules: the single-source eviction, the loop
    // refusal, the suspended-cell bookkeeping and the store write are
    // all inside this one call.
    MatrixApplyClick(m, c.row, c.col);
    if (m->hub_api.nudge) m->hub_api.nudge();
    update();
    emit routingEdited();
}

void MatrixWidget::mouseMoveEvent(QMouseEvent* e) {
    const EmuModel* m = m_win->model();
    const Cell c = cellAt(e->pos());
    if (c.row == m_hot.row && c.col == m_hot.col) return;
    m_hot = c;
    update();
    if (c.row >= 0) {
        const QString tip = MatrixCellForbidden(m, c.row, c.col)
            ? QString()
            : QStringLiteral("%1  →  %2").arg(rowName(m, c.row), colName(m, c.col));
        setToolTip(tip);
    } else {
        setToolTip(QString());
    }
}

void MatrixWidget::leaveEvent(QEvent*) {
    m_hot = Cell();
    update();
}
