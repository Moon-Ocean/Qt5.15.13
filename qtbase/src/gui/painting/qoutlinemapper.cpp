/****************************************************************************
**
** Copyright (C) 2016 The Qt Company Ltd.
** Contact: https://www.qt.io/licensing/
**
** This file is part of the QtGui module of the Qt Toolkit.
**
** $QT_BEGIN_LICENSE:LGPL$
** Commercial License Usage
** Licensees holding valid commercial Qt licenses may use this file in
** accordance with the commercial license agreement provided with the
** Software or, alternatively, in accordance with the terms contained in
** a written agreement between you and The Qt Company. For licensing terms
** and conditions see https://www.qt.io/terms-conditions. For further
** information use the contact form at https://www.qt.io/contact-us.
**
** GNU Lesser General Public License Usage
** Alternatively, this file may be used under the terms of the GNU Lesser
** General Public License version 3 as published by the Free Software
** Foundation and appearing in the file LICENSE.LGPL3 included in the
** packaging of this file. Please review the following information to
** ensure the GNU Lesser General Public License version 3 requirements
** will be met: https://www.gnu.org/licenses/lgpl-3.0.html.
**
** GNU General Public License Usage
** Alternatively, this file may be used under the terms of the GNU
** General Public License version 2.0 or (at your option) the GNU General
** Public license version 3 or any later version approved by the KDE Free
** Qt Foundation. The licenses are as published by the Free Software
** Foundation and appearing in the file LICENSE.GPL2 and LICENSE.GPL3
** included in the packaging of this file. Please review the following
** information to ensure the GNU General Public License requirements will
** be met: https://www.gnu.org/licenses/gpl-2.0.html and
** https://www.gnu.org/licenses/gpl-3.0.html.
**
** $QT_END_LICENSE$
**
****************************************************************************/

#include "qoutlinemapper_p.h"

#include "qbezier_p.h"
#include "qmath.h"
#include "qpainterpath_p.h"
#include "qscopedvaluerollback.h"

#include <stdlib.h>

QT_BEGIN_NAMESPACE

#define qreal_to_fixed_26_6(f) (qRound(f * 64))




static const QRectF boundingRect(const QPointF *points, int pointCount)
{
    const QPointF *e = points;
    const QPointF *last = points + pointCount;
    qreal minx, maxx, miny, maxy;
    minx = maxx = e->x();
    miny = maxy = e->y();
    while (++e < last) {
        if (e->x() < minx)
            minx = e->x();
        else if (e->x() > maxx)
            maxx = e->x();
        if (e->y() < miny)
            miny = e->y();
        else if (e->y() > maxy)
            maxy = e->y();
    }
    return QRectF(QPointF(minx, miny), QPointF(maxx, maxy));
}

void QOutlineMapper::curveTo(const QPointF &cp1, const QPointF &cp2, const QPointF &ep) {
#ifdef QT_DEBUG_CONVERT
    printf("QOutlineMapper::curveTo() (%f, %f)\n", ep.x(), ep.y());
#endif

    if (!m_elements.size())
        return;
    QBezier bezier = QBezier::fromPoints(m_elements.last(), cp1, cp2, ep);

    bool outsideClip = false;
    // Test one point first before doing a full intersection test.
    if (!QRectF(m_clip_rect).contains(m_transform.map(ep))) {
        QRectF potentialCurveArea = m_transform.mapRect(bezier.bounds());
        outsideClip = !potentialCurveArea.intersects(m_clip_rect);
    }
    if (outsideClip) {
        // The curve is entirely outside the clip rect, so just
        // approximate it with a line that closes the path.
        lineTo(ep);
    } else {
        // Long arcs need tighter subdivision to keep narrow strokes smooth.
        const qreal extent = qMax(qAbs(cp1.x() - ep.x()), qAbs(cp1.y() - ep.y()));
        const bool longArc = extent > m_curve_threshold * 256;
        const qreal threshold = longArc ? m_curve_threshold * 0.25 : m_curve_threshold;
        if (longArc) {
            // During a control-point edit the adjoining cubics change, but
            // flattening the rest of the path gives exactly the same vertices.
            struct Segment {
                QBezier curve;
                qreal tolerance;
                QVector<QPointF> points;
            };
            static thread_local Segment segments[64][2];
            // For grid-aligned controls, even nine cubic subdivisions
            // (27 extra fractional bits) are exact in double precision.
            // Translate only these curves to share their subdivision.
            const auto onGrid = [](qreal v) {
                return qAbs(v) <= 32768 && v * 64 == int(v * 64);
            };
            const auto aligned = [&](QPointF p) { return onGrid(p.x()) && onGrid(p.y()); };
            const bool relative = sizeof(qreal) == sizeof(double) && aligned(bezier.pt1())
                    && aligned(cp1) && aligned(cp2) && aligned(ep);
            const QPointF origin = relative ? bezier.pt1() : QPointF();
            const QBezier key = relative ? QBezier::fromPoints(QPointF(), cp1 - origin,
                                                               cp2 - origin, ep - origin) : bezier;
            auto &bucket = segments[qHashBits(&key, sizeof(key)) & 63];
            const auto matches = [&](const Segment &s) {
                return !s.points.isEmpty() && s.tolerance == threshold
                    && !memcmp(&key, &s.curve, sizeof(key));
            };
            Segment &segment = bucket[0];
            const Segment *hit = matches(segment) ? &segment : matches(bucket[1]) ? &bucket[1] : nullptr;
            const int start = m_elements.size();
            if (hit) {
                const auto &points = hit->points;
                m_elements.resize(start + points.size());
                memcpy(m_elements.data() + start, points.constData(), points.size() * sizeof(QPointF));
            } else {
                key.addToPolygon(m_elements, threshold);
                const int n = m_elements.size() - start;
                if (n >= 8 && n <= 128) {
                    qSwap(segment, bucket[1]);
                    segment.curve = key;
                    segment.tolerance = threshold;
                    segment.points.resize(n);
                    memcpy(segment.points.data(), m_elements.data() + start, n * sizeof(QPointF));
                }
            }
            if (relative) {
                for (int i = start; i < m_elements.size(); ++i)
                    m_elements.data()[i] += origin;
            }
        } else {
            bezier.addToPolygon(m_elements, threshold);
        }
        const int first = m_element_types.size();
        m_element_types.resize(m_elements.size());
        std::fill(m_element_types.data() + first, m_element_types.data() + m_elements.size(),
                  QPainterPath::LineToElement);
    }
    Q_ASSERT(m_elements.size() == m_element_types.size());
}


QT_FT_Outline *QOutlineMapper::convertPath(const QPainterPath &path)
{
    Q_ASSERT(!path.isEmpty());
    int elmCount = path.elementCount();
#ifdef QT_DEBUG_CONVERT
    printf("QOutlineMapper::convertPath(), size=%d\n", elmCount);
#endif
    beginOutline(path.fillRule());

    for (int index=0; index<elmCount; ++index) {
        const QPainterPath::Element &elm = path.elementAt(index);

        switch (elm.type) {

        case QPainterPath::MoveToElement:
            if (index == elmCount - 1)
                continue;
            moveTo(elm);
            break;

        case QPainterPath::LineToElement:
            lineTo(elm);
            break;

        case QPainterPath::CurveToElement:
            curveTo(elm, path.elementAt(index + 1), path.elementAt(index + 2));
            index += 2;
            break;

        default:
            break; // This will never hit..
        }
    }

    endOutline();
    return outline();
}

QT_FT_Outline *QOutlineMapper::convertPath(const QVectorPath &path)
{
    int count = path.elementCount();

#ifdef QT_DEBUG_CONVERT
    printf("QOutlineMapper::convertPath(VP), size=%d\n", count);
#endif
    beginOutline(path.hasWindingFill() ? Qt::WindingFill : Qt::OddEvenFill);

    // Flattening uses logical coordinates and the scale-dependent error
    // tolerance. Reuse it for small repeated affine shapes, but only when
    // no curve can have been replaced by an off-clip closing line.
    struct Flattened {
        QVector<qreal> input;
        QVector<QPainterPath::ElementType> commands, lines;
        QVector<QPointF> vertices;
        int start;
        qreal threshold;
    };
    static thread_local Flattened last;
    const bool reusable = count >= 8 && count <= 128 && path.elements() && path.isCurved()
            && m_transform.type() >= QTransform::TxRotate && m_transform.isAffine()
            && QRectF(m_clip_rect).contains(m_transform.mapRect(path.controlPointRect()));
    QPointF delta;
    const auto sameGeometry = [&]() {
        const auto *old = last.input.constData();
        const auto *points = path.points();
        if (!memcmp(old, points, 2 * count * sizeof(qreal)))
            return true;
        if (!path.isConvex() || last.start != 0)
            return false;
        delta = QPointF(points[0] - old[0], points[1] - old[1]);
        // A translation does not change subdivision. Only reuse the
        // flattened vertices when every control point moves with it.
        for (int i = 0; i < count * 2; i += 2) {
            if (old[i] + delta.x() != points[i] || old[i+1] + delta.y() != points[i+1])
                return false;
        }
        return true;
    };
    if (reusable && last.commands.size() == count && last.threshold == m_curve_threshold
        && !memcmp(last.commands.constData(), path.elements(), count * sizeof(*path.elements()))
        && sameGeometry()) {
        const int n = last.vertices.size();
        m_elements.resize(n);
        m_element_types.resize(n);
        if (delta.x() == 0 && delta.y() == 0)
            memcpy(m_elements.data(), last.vertices.constData(), n * sizeof(QPointF));
        else
            for (int i = 0; i < n; ++i)
                m_elements.data()[i] = last.vertices.at(i) + delta;
        memcpy(m_element_types.data(), last.lines.constData(), n * sizeof(*path.elements()));
        m_subpath_start = last.start;
        endOutline();
        return outline();
    }

    // Long stroke outlines contain a large number of short segments.
    // Reserve once before appending, and use the actual flattened size
    // for the device points below.
    if (count >= 256 && count <= 65536) {
        m_elements.reserve(count);
        m_element_types.reserve(count);
    }
    if (path.elements()) {
        // TODO: if we do closing of subpaths in convertElements instead we
        // could avoid this loop
        const QPainterPath::ElementType *elements = path.elements();
        const QPointF *points = reinterpret_cast<const QPointF *>(path.points());

        // Editing a few control points often leaves most short cubics of
        // the stroked outline intact. The ordinal only selects a slot.
        // Require identical coordinates and tolerance, and never remember
        // a curve that could have been replaced by an off-clip line.
        struct Cubic {
            QPointF input[4];
            QPointF lines[12];
            qreal threshold = 0;
            int size = 0;
        };
        static thread_local QVector<Cubic> cubics;
        constexpr int maxCubics = 256;
        const bool reuseCubics = count >= 256 && count <= 4096 && m_transform.isAffine()
                && QRectF(m_clip_rect).contains(m_transform.mapRect(path.controlPointRect()));
        int ordinal = 0;
        for (int index = 0; index < count; ++index) {
            switch (elements[index]) {
                case QPainterPath::MoveToElement:
                    if (index == count - 1)
                        continue;
                    moveTo(points[index]);
                    break;

                case QPainterPath::LineToElement:
                    lineTo(points[index]);
                    break;

                case QPainterPath::CurveToElement: {
                    Cubic *c = nullptr;
                    const int start = m_elements.size();
                    if (reuseCubics && ordinal < maxCubics && start) {
                        if (cubics.isEmpty())
                            cubics.resize(maxCubics);
                        c = &cubics[ordinal++];
                    }
                    if (c && c->size && c->threshold == m_curve_threshold
                        && !memcmp(c->input, &m_elements.last(), sizeof(QPointF))
                        && !memcmp(c->input + 1, points + index, 3 * sizeof(QPointF))) {
                        m_elements.resize(start + c->size);
                        m_element_types.resize(start + c->size);
                        memcpy(m_elements.data() + start, c->lines, c->size * sizeof(QPointF));
                        std::fill_n(m_element_types.data() + start, c->size, QPainterPath::LineToElement);
                    } else {
                        curveTo(points[index], points[index+1], points[index+2]);
                        const int n = m_elements.size() - start;
                        if (c && n > 1 && n <= int(sizeof(c->lines) / sizeof(QPointF))) {
                            c->input[0] = m_elements.at(start - 1);
                            memcpy(c->input + 1, points + index, 3 * sizeof(QPointF));
                            memcpy(c->lines, m_elements.data() + start, n * sizeof(QPointF));
                            c->threshold = m_curve_threshold;
                            c->size = n;
                        }
                    }
                    index += 2;
                    break;
                }

                default:
                    break; // This will never hit..
            }
        }

    } else {
        // ### We can kill this copying and just use the buffer straight...

        m_elements.resize(count);
        if (count)
            memcpy(static_cast<void *>(m_elements.data()), static_cast<const void *>(path.points()), count* sizeof(QPointF));

        m_element_types.resize(0);
    }

    if (reusable && m_elements.size() > 0 && m_elements.size() <= 512) {
        last.commands = QVector<QPainterPath::ElementType>(path.elements(), path.elements() + count);
        last.input = QVector<qreal>(path.points(), path.points() + 2 * count);
        last.vertices = QVector<QPointF>(m_elements.data(), m_elements.data() + m_elements.size());
        last.lines = QVector<QPainterPath::ElementType>(m_element_types.data(), m_element_types.data() + m_element_types.size());
        last.start = m_subpath_start;
        last.threshold = m_curve_threshold;
    }
    endOutline();
    return outline();
}


void QOutlineMapper::endOutline()
{
    closeSubpath();

    if (m_elements.isEmpty()) {
        memset(&m_outline, 0, sizeof(m_outline));
        return;
    }

    QPointF *elements = m_elements.data();

    m_points.reserve(m_elements.size());
    m_tags.reserve(m_elements.size());
    // Transform the outline
    if (m_transform.isIdentity()) {
        // Nothing to do
    } else if (m_transform.type() < QTransform::TxProject) {
        for (int i = 0; i < m_elements.size(); ++i)
            elements[i] = m_transform.map(elements[i]);
    } else {
        const QVectorPath vp((qreal *)elements, m_elements.size(),
                             m_element_types.size() ? m_element_types.data() : nullptr);
        QPainterPath path = vp.convertToPainterPath();
        path = m_transform.map(path);
        if (!(m_outline.flags & QT_FT_OUTLINE_EVEN_ODD_FILL))
            path.setFillRule(Qt::WindingFill);
        if (path.isEmpty()) {
            m_valid = false;
        } else {
            QTransform oldTransform = m_transform;
            m_transform.reset();
            convertPath(path);
            m_transform = oldTransform;
        }
        return;
    }

    controlPointRect = boundingRect(elements, m_elements.size());

#ifdef QT_DEBUG_CONVERT
    printf(" - control point rect (%.2f, %.2f) %.2f x %.2f, clip=(%d,%d, %dx%d)\n",
           controlPointRect.x(), controlPointRect.y(),
           controlPointRect.width(), controlPointRect.height(),
           m_clip_rect.x(), m_clip_rect.y(), m_clip_rect.width(), m_clip_rect.height());
#endif


    // Check for out of dev bounds...
    const bool do_clip = !m_in_clip_elements && ((controlPointRect.left() < -QT_RASTER_COORD_LIMIT
                          || controlPointRect.right() > QT_RASTER_COORD_LIMIT
                          || controlPointRect.top() < -QT_RASTER_COORD_LIMIT
                          || controlPointRect.bottom() > QT_RASTER_COORD_LIMIT
                          || controlPointRect.width() > QT_RASTER_COORD_LIMIT
                          || controlPointRect.height() > QT_RASTER_COORD_LIMIT));

    if (do_clip) {
        clipElements(elements, elementTypes(), m_elements.size());
    } else {
        convertElements(elements, elementTypes(), m_elements.size());
    }
}

void QOutlineMapper::convertElements(const QPointF *elements,
                                       const QPainterPath::ElementType *types,
                                       int element_count)
{

    if (types && element_count >= 24
        && std::find(types, types + element_count, QPainterPath::CurveToElement) == types + element_count) {
        // Most expanded strokes have already been flattened by curveTo().
        // Reserve a contiguous output range and set all on-curve tags at once.
        m_points.resize(element_count);
        m_tags.resize(element_count);
        memset(m_tags.data(), QT_FT_CURVE_TAG_ON, element_count);
        auto *dst = m_points.data();
        for (int i = 0; i < element_count; ++i) {
            if (i && types[i] == QPainterPath::MoveToElement)
                m_contours << i - 1;
            dst[i] = {qreal_to_fixed_26_6(elements[i].x()), qreal_to_fixed_26_6(elements[i].y())};
        }
    } else if (types) {
        // Translate into FT coords
        const QPointF *e = elements;
        for (int i=0; i<element_count; ++i) {
            switch (*types) {
            case QPainterPath::MoveToElement:
                {
                    QT_FT_Vector pt_fixed = { qreal_to_fixed_26_6(e->x()),
                                              qreal_to_fixed_26_6(e->y()) };
                    if (i != 0)
                        m_contours << m_points.size() - 1;
                    m_points << pt_fixed;
                    m_tags <<  QT_FT_CURVE_TAG_ON;
                }
                break;

            case QPainterPath::LineToElement:
                {
                    QT_FT_Vector pt_fixed = { qreal_to_fixed_26_6(e->x()),
                                              qreal_to_fixed_26_6(e->y()) };
                    m_points << pt_fixed;
                    m_tags << QT_FT_CURVE_TAG_ON;
                }
                break;

            case QPainterPath::CurveToElement:
                {
                    QT_FT_Vector cp1_fixed = { qreal_to_fixed_26_6(e->x()),
                                               qreal_to_fixed_26_6(e->y()) };
                    ++e;
                    QT_FT_Vector cp2_fixed = { qreal_to_fixed_26_6((e)->x()),
                                               qreal_to_fixed_26_6((e)->y()) };
                    ++e;
                    QT_FT_Vector ep_fixed = { qreal_to_fixed_26_6((e)->x()),
                                              qreal_to_fixed_26_6((e)->y()) };

                    m_points << cp1_fixed << cp2_fixed << ep_fixed;
                    m_tags << QT_FT_CURVE_TAG_CUBIC
                           << QT_FT_CURVE_TAG_CUBIC
                           << QT_FT_CURVE_TAG_ON;

                    types += 2;
                    i += 2;
                }
                break;
            default:
                break;
            }
            ++types;
            ++e;
        }
    } else {
        // Plain polygon...
        const QPointF *last = elements + element_count;
        const QPointF *e = elements;
        while (e < last) {
            QT_FT_Vector pt_fixed = { qreal_to_fixed_26_6(e->x()),
                                      qreal_to_fixed_26_6(e->y()) };
            m_points << pt_fixed;
            m_tags << QT_FT_CURVE_TAG_ON;
            ++e;
        }
    }

    // close the very last subpath
    m_contours << m_points.size() - 1;

    m_outline.n_contours = m_contours.size();
    m_outline.n_points = m_points.size();

    m_outline.points = m_points.data();
    m_outline.tags = m_tags.data();
    m_outline.contours = m_contours.data();

#ifdef QT_DEBUG_CONVERT
    printf("QOutlineMapper::endOutline\n");

    printf(" - contours: %d\n", m_outline.n_contours);
    for (int i=0; i<m_outline.n_contours; ++i) {
        printf("   - %d\n", m_outline.contours[i]);
    }

    printf(" - points: %d\n", m_outline.n_points);
    for (int i=0; i<m_outline.n_points; ++i) {
        printf("   - %d -- %.2f, %.2f, (%d, %d)\n", i,
               (double) (m_outline.points[i].x / 64.0),
               (double) (m_outline.points[i].y / 64.0),
               (int) m_outline.points[i].x, (int) m_outline.points[i].y);
    }
#endif
}

void QOutlineMapper::clipElements(const QPointF *elements,
                                    const QPainterPath::ElementType *types,
                                    int element_count)
{
    // We could save a bit of time by actually implementing them fully
    // instead of going through convenience functionallity, but since
    // this part of code hardly every used, it shouldn't matter.

    QScopedValueRollback<bool> in_clip_elements(m_in_clip_elements, true);

    QPainterPath path;

    if (!(m_outline.flags & QT_FT_OUTLINE_EVEN_ODD_FILL))
        path.setFillRule(Qt::WindingFill);

    if (types) {
        for (int i=0; i<element_count; ++i) {
            switch (types[i]) {
            case QPainterPath::MoveToElement:
                path.moveTo(elements[i]);
                break;

            case QPainterPath::LineToElement:
                path.lineTo(elements[i]);
                break;

            case QPainterPath::CurveToElement:
                path.cubicTo(elements[i], elements[i+1], elements[i+2]);
                i += 2;
                break;
            default:
                break;
            }
        }
    } else {
        path.moveTo(elements[0]);
        for (int i=1; i<element_count; ++i)
            path.lineTo(elements[i]);
    }

    QPainterPath clipPath;
    clipPath.addRect(m_clip_rect);
    QPainterPath clippedPath = path.intersected(clipPath);
    if (clippedPath.isEmpty()) {
        m_valid = false;
    } else {
        QTransform oldTransform = m_transform;
        m_transform.reset();
        convertPath(clippedPath);
        m_transform = oldTransform;
    }
}

QT_END_NAMESPACE
