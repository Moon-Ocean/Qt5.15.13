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

#include <QtCore/qglobal.h>
#include <QtCore/qmutex.h>

#define QT_FT_BEGIN_HEADER
#define QT_FT_END_HEADER

#include <private/qrasterdefs_p.h>
#include <private/qgrayraster_p.h>

#include <qpainterpath.h>
#include <qdebug.h>
#include <qbitmap.h>
#include <qmath.h>
#include <qrandom.h>
#include <QtCore/qcache.h>
#if QT_CONFIG(thread)
#include <QtCore/qcoreapplication.h>
#include <QtCore/qsemaphore.h>
#include <QtCore/qthreadpool.h>
#endif
#include <qvarlengtharray.h>
#include <private/qvectorpath_p.h>

//   #include <private/qdatabuffer_p.h>
//   #include <private/qpainter_p.h>
#include <private/qtextengine_p.h>
#include <private/qfontengine_p.h>
#include <private/qpixmap_raster_p.h>
//   #include <private/qpolygonclipper_p.h>
//   #include <private/qrasterizer_p.h>
#include <private/qimage_p.h>
#include <private/qstatictext_p.h>
#include <private/qcosmeticstroker_p.h>
#include "qmemrotate_p.h"
#include "qrgba64_p.h"

#include "qpaintengine_raster_p.h"
#include "qrasternodecache_p.h"
#ifdef Q_OS_MACOS
#include "qcoregraphics_p.h"
#include <QtCore/qscopedvaluerollback.h>
#endif
#ifdef Q_OS_WIN
#include "qwindowsglyphbatch_p.h"
#endif
//   #include "qbezier_p.h"
#include "qoutlinemapper_p.h"

#include <limits.h>
#include <algorithm>

#ifdef Q_OS_WIN
#  include <QtCore/qscopedvaluerollback.h>
#  include <private/qfontengine_p.h>
#  include <qt_windows.h>
#ifdef Q_OS_WIN64
#    include <malloc.h>
#  endif
#endif

QT_BEGIN_NAMESPACE

class QRectVectorPath : public QVectorPath {
public:
    inline void set(const QRect &r) {
        qreal left = r.x();
        qreal right = r.x() + r.width();
        qreal top = r.y();
        qreal bottom = r.y() + r.height();
        pts[0] = left;
        pts[1] = top;
        pts[2] = right;
        pts[3] = top;
        pts[4] = right;
        pts[5] = bottom;
        pts[6] = left;
        pts[7] = bottom;
    }

    inline void set(const QRectF &r) {
        qreal left = r.x();
        qreal right = r.x() + r.width();
        qreal top = r.y();
        qreal bottom = r.y() + r.height();
        pts[0] = left;
        pts[1] = top;
        pts[2] = right;
        pts[3] = top;
        pts[4] = right;
        pts[5] = bottom;
        pts[6] = left;
        pts[7] = bottom;
    }
    inline QRectVectorPath(const QRect &r)
        : QVectorPath(pts, 4, nullptr, QVectorPath::RectangleHint | QVectorPath::ImplicitClose)
    {
        set(r);
    }
    inline QRectVectorPath(const QRectF &r)
        : QVectorPath(pts, 4, nullptr, QVectorPath::RectangleHint | QVectorPath::ImplicitClose)
    {
        set(r);
    }
    inline QRectVectorPath()
        : QVectorPath(pts, 4, nullptr, QVectorPath::RectangleHint | QVectorPath::ImplicitClose)
    { }

    qreal pts[8];
};

Q_GUI_EXPORT extern bool qt_scaleForTransform(const QTransform &transform, qreal *scale); // qtransform.cpp

#define qreal_to_fixed_26_6(f) (int(f * 64))
#define qt_swap_int(x, y) { int tmp = (x); (x) = (y); (y) = tmp; }
#define qt_swap_qreal(x, y) { qreal tmp = (x); (x) = (y); (y) = tmp; }

// #define QT_DEBUG_DRAW
#ifdef QT_DEBUG_DRAW
void dumpClip(int width, int height, const QClipData *clip);
#endif

#define QT_FAST_SPANS


// A little helper macro to get a better approximation of dimensions.
// If we have a rect that starting at 0.5 of width 3.5 it should span
// 4 pixels.
#define int_dim(pos, dim) (int(pos+dim) - int(pos))

static const qreal aliasedCoordinateDelta = 0.5 - 0.015625;

#ifdef Q_OS_WIN

static inline bool winClearTypeFontsEnabled()
{
#ifdef Q_OS_WINRT
    return false;
#else // Q_OS_WINRT
    UINT result = 0;
#if !defined(SPI_GETFONTSMOOTHINGTYPE) // MinGW
#    define SPI_GETFONTSMOOTHINGTYPE  0x200A
#    define FE_FONTSMOOTHINGCLEARTYPE 0x002
#endif
    SystemParametersInfo(SPI_GETFONTSMOOTHINGTYPE, 0, &result, 0);
    return result == FE_FONTSMOOTHINGCLEARTYPE;
#endif // !Q_OS_WINRT
}

/*!
    \internal
 */
bool QRasterPaintEngine::clearTypeFontsEnabled()
{
    static const bool result = winClearTypeFontsEnabled();
    return result;
}

#endif // Q_OS_WIN



/********************************************************************************
 * Span functions
 */
static void qt_span_fill_clipRect(int count, const QSpan *spans, void *userData);
static void qt_span_fill_clipped(int count, const QSpan *spans, void *userData);
static void qt_span_clip(int count, const QSpan *spans, void *userData);

struct ClipData
{
    QClipData *oldClip;
    QClipData *newClip;
    Qt::ClipOperation operation;
};

#if defined(QT_COMPILER_SUPPORTS_AVX2)
extern void qt_opaqueSpans_avx2(uchar *, int, const QSpan *, int, uint);
#endif

// Cache device-space coverage only. The brush, destination, composition and
// painter clip are always evaluated by the current span processor.
template <typename Render>
static void runRasterBatch(int count, const Render &render, int workerLimit = 3);

namespace {
// Avoid dispatching a bulk memory fill for each short scanline.
static Q_ALWAYS_INLINE void fillRun(uint *dst, uint color, int n)
{
#if defined(__SSE2__) || defined(__ARM_NEON__)
    if (n >= 4 && n <= 128) {
#  if defined(__SSE2__)
        const auto v = _mm_set1_epi32(color);
        const auto store = [=](uint *p) { _mm_storeu_si128(reinterpret_cast<__m128i *>(p), v); };
#  else
        const auto v = vdupq_n_u32(color);
        const auto store = [=](uint *p) { vst1q_u32(p, v); };
#  endif
        int i = 0;
        for (; i + 16 <= n; i += 16) {
            store(dst + i);
            store(dst + i + 4);
            store(dst + i + 8);
            store(dst + i + 12);
        }
        for (; i + 4 <= n; i += 4)
            store(dst + i);
        if (i < n)
            store(dst + n - 4);
        return;
    }
#endif
    qt_memfill(dst, color, n);
}

using RasterStrips = QVector<QVector<QSpan>>;

static bool paintSolidRuns(bool opaque, const QSpan *spans, int count, ProcessSpans blend, void *data,
                           int dx, int dy, const RasterStrips *strips = nullptr)
{
    if (blend == qt_span_clip || blend == qt_span_fill_clipped)
        return false;
    auto *brush = static_cast<QSpanData *>(data);
    if (brush->type != QSpanData::Solid || !brush->solidColor.isOpaque())
        return false;
    auto *rb = brush->rasterBuffer;
    if ((rb->format != QImage::Format_RGB32 && rb->format != QImage::Format_ARGB32_Premultiplied)
        || (rb->compositionMode != QPainter::CompositionMode_Source
            && rb->compositionMode != QPainter::CompositionMode_SourceOver))
        return false;
#ifdef Q_OS_WIN
    if (rb->textOutlineCoverage)
        return false;
#endif
    const bool clipped = blend == qt_span_fill_clipRect;
    if (strips && (clipped || dx || dy || opaque))
        return false;
    if (!clipped && blend != brush->unclipped_blend)
        return false;
    const QRect bounds = clipped ? brush->clip->clipRect : QRect(0, 0, rb->width(), rb->height());
    const int xmin = bounds.left() - dx, xmax = bounds.right() + 1 - dx;
    const int ymin = bounds.top() - dy, ymax = bounds.bottom() - dy;
    const uint color = brush->solidColor.toArgb32();
#if defined(QT_COMPILER_SUPPORTS_AVX2)
    if (opaque && !clipped && !dx && !dy && qCpuHasFeature(ArchHaswell)) {
        qt_opaqueSpans_avx2(rb->buffer(), rb->bytesPerLine(), spans, count, color);
        return true;
    }
#else
    Q_UNUSED(opaque);
#endif
    uint levels[256];
    const bool lookup = strips || count >= 1024;
    if (lookup) {
        for (uint i = 0; i < 256; ++i)
            levels[i] = BYTE_MUL(color, i);
    }
    if (!clipped && !dx && !dy) {
        const auto paint = [&](const QSpan *runs, int begin, int end) {
            for (int i = begin; i < end; ++i) {
                const QSpan &span = runs[i];
                uint *dst = reinterpret_cast<uint *>(rb->scanLine(span.y)) + span.x;
                const uint alpha = span.coverage;
                if (alpha == 255) {
                    if (span.len == 1)
                        *dst = color;
                    else
                        fillRun(dst, color, span.len);
                } else {
                    const uint ink = lookup ? levels[alpha] : BYTE_MUL(color, alpha);
                    for (int j = 0; j < span.len; ++j)
                        dst[j] = ink + BYTE_MUL(dst[j], 255 - alpha);
                }
            }
        };
        if (strips || (!opaque && count >= 24576)) {
            // AA spans arrive in scan order. Partition only on row
            // boundaries so workers never touch the same destination.
            QAtomicInt next(0);
            runRasterBatch(8, [&] {
                for (;;) {
                    const int part = next.fetchAndAddRelaxed(1);
                    if (part >= (strips ? strips->size() : 8))
                        break;
                    if (strips) {
                        const auto &runs = strips->at(part);
                        paint(runs.constData(), 0, runs.size());
                        continue;
                    }
                    int begin = part * count / 8;
                    int end = (part + 1) * count / 8;
                    while (begin && begin < count && spans[begin - 1].y == spans[begin].y)
                        ++begin;
                    while (end < count && spans[end - 1].y == spans[end].y)
                        ++end;
                    paint(spans, begin, end);
                }
            });
        } else {
            paint(spans, 0, count);
        }
        return true;
    }
    for (int i = 0; i < count; ++i) {
        const QSpan &span = spans[i];
        const int y = span.y;
        if (y < ymin || y > ymax)
            continue;
        const int start = qMax(xmin, int(span.x));
        const int end = qMin(xmax, span.x + span.len);
        if (end <= start)
            continue;
        uint *dst = reinterpret_cast<uint *>(rb->scanLine(y + dy)) + (start + dx);
        const int n = end - start;
        const uint alpha = span.coverage;
        if (alpha == 255) {
            if (n == 1)
                *dst = color;
            else
                fillRun(dst, color, n);
        } else {
            const uint ink = lookup ? levels[alpha] : BYTE_MUL(color, alpha);
            for (int j = 0; j < n; ++j)
                dst[j] = ink + BYTE_MUL(dst[j], 255 - alpha);
        }
    }
    return true;
}

struct RasterCoverage
{
    QVector<QT_FT_Vector> points;
    QVector<int> contours;
    QByteArray tags;
    QVector<QSpan> spans;
    RasterStrips strips;
    QVector<int> batchSizes;
    QVector<qreal> vertices;
    QVector<QPainterPath::ElementType> elements;
    QTransform matrix;
    QRect deviceBounds;
    uint pathHints = 0;
    bool opaque = false;
    QRect clippedBounds;
    int flags = 0;
    int x = 0;
    int y = 0;

    bool matches(const QT_FT_Outline &o, int mode, int dx, int dy) const
    {
        if (flags != mode || points.size() != o.n_points || contours.size() != o.n_contours
            || memcmp(contours.constData(), o.contours, o.n_contours * sizeof(int))
            || memcmp(tags.constData(), o.tags, o.n_points))
            return false;
        if (!dx && !dy)
            return !memcmp(points.constData(), o.points, o.n_points * sizeof(QT_FT_Vector));
        const auto *p = points.constData();
        for (int i = 0; i < o.n_points; ++i)
            if (p[i].x + dx * 64 != o.points[i].x || p[i].y + dy * 64 != o.points[i].y)
                return false;
        return true;
    }

    void replay(ProcessSpans blend, void *data, int dx, int dy) const
    {
        // Coverage generated inside the current rectangular clip can
        // use contiguous scanlines without clipping every span again.
        if (!dx && !dy && blend == qt_span_fill_clipRect && deviceBounds.isValid()) {
            auto *brush = static_cast<QSpanData *>(data);
            if (brush->type == QSpanData::Solid && brush->unclipped_blend
                && brush->clip->clipRect.contains(deviceBounds))
                blend = brush->unclipped_blend;
        }
        // Keep a reference across callbacks, including reentrant paint devices.
        if (paintSolidRuns(opaque, spans.constData(), spans.size(), blend, data, dx, dy,
                           strips.isEmpty() ? nullptr : &strips))
            return;
        // Other compositors and translated replays expect contiguous spans.
        QVector<QSpan> buffer = spans;
        if (!strips.isEmpty()) {
            int count = 0;
            for (const auto &strip : strips)
                count += strip.size();
            buffer.reserve(count);
            for (const auto &strip : strips)
                buffer += strip;
        }
        const auto &saved = buffer;
        if (!batchSizes.isEmpty()) {
            // Gradient and texture interpolation can restart at each callback.
            const auto sizes = batchSizes;
            int start = 0;
            QVarLengthArray<QSpan, 256> scratch;
            for (int n : sizes) {
                const auto *src = saved.constData() + start;
                if (dx || dy || blend == qt_span_fill_clipRect) {
                    scratch.resize(n);
                    for (int i = 0; i < n; ++i) {
                        scratch[i] = src[i];
                        scratch[i].x += dx;
                        scratch[i].y += dy;
                    }
                    src = scratch.constData();
                }
                blend(n, src, data);
                start += n;
            }
            return;
        }
        if (!dx && !dy && blend != qt_span_fill_clipRect) {
            blend(saved.size(), saved.constData(), data);
            return;
        }
        // Rectangular clip processors edit their input. Trim invisible
        // rows before copying and never hand them the retained span buffer.
        int begin = 0;
        int end = saved.size();
        if (blend == qt_span_fill_clipRect && end > 256) {
            const QRect clip = static_cast<QSpanData *>(data)->clip->clipRect;
            const auto before = [](const QSpan &span, int y) { return span.y < y; };
            begin = int(std::lower_bound(saved.cbegin(), saved.cend(), clip.top() - dy, before) - saved.cbegin());
            end = int(std::lower_bound(saved.cbegin(), saved.cend(), clip.bottom() + 1 - dy, before) - saved.cbegin());
        }
        QSpan translated[256];
        for (int i = begin; i < end; i += 256) {
            const int n = qMin(256, end - i);
            if (!dx && !dy) {
                memcpy(translated, saved.constData() + i, n * sizeof(QSpan));
                blend(n, translated, data);
                continue;
            }
            for (int j = 0; j < n; ++j) {
                translated[j] = saved[i+j];
                translated[j].x += dx;
                translated[j].y += dy;
            }
            blend(n, translated, data);
        }
    }
};

struct RasterRecorder
{
    ProcessSpans callback;
    void *data;
    QVector<QSpan> spans;
    bool overflow;
    QVector<int> *batchSizes;
    bool opaque = false;

    static void record(int n, const QSpan *src, void *opaque)
    {
        auto &r = *static_cast<RasterRecorder *>(opaque);
        if (!r.overflow && n > 0) {
            const int used = r.spans.size();
            if (n > 49152 - used) {
                r.overflow = true;
            } else {
                if (r.batchSizes)
                    r.batchSizes->append(n);
                r.spans.resize(used + n);
                memcpy(r.spans.data() + used, src, n * sizeof(QSpan));
            }
        }
        if (!r.opaque || !paintSolidRuns(true, src, n, r.callback, r.data, 0, 0))
            r.callback(n, src, r.data);
    }
};

// The symmetric difference of two aliased odd-even fills consists
// only of the edited edges. Close each version of the changed subpath
// with the same chord. The two chords cancel, even for self-intersections.
static bool updateParity(QRasterPaintEnginePrivate *d, const QVectorPath &path,
                         RasterCoverage &old, const QRasterPaintEngineState *state)
{
    const int count = path.elementCount();
    const auto *types = path.elements();
    if (!old.opaque || old.flags != QT_FT_OUTLINE_EVEN_ODD_FILL || old.deviceBounds != d->deviceRect
        || old.pathHints != path.hints() || old.elements.size() != count
        || old.matrix != state->matrix || old.spans.isEmpty()
        || memcmp(old.elements.constData(), types, count * sizeof(*types)))
        return false;
    const auto *a = old.vertices.constData();
    const auto *b = path.points();
    int first = 0, last = count - 1;
    const auto same = [&](int i) { return !memcmp(a + 2*i, b + 2*i, 2 * sizeof(qreal)); };
    if (!same(0) || !same(last))
        return false;
    while (first < last && same(first + 1))
        ++first;
    while (last > first && same(last - 1))
        --last;
    if (first == last)
        return false;
    // Extend to unchanged endpoints. A cubic has two controls and
    // an endpoint, the latter two both marked CurveToDataElement.
    while (first && (types[first + 1] == QPainterPath::CurveToDataElement))
        --first;
    while (last + 1 < count && types[last + 1] == QPainterPath::CurveToDataElement)
        ++last;
    const int n = last - first + 1;
    if (n * 2 > count || n > 128)
        return false;
    for (int i = first + 1; i <= last; ++i)
        if (types[i] == QPainterPath::MoveToElement)
            return false;

    // Both outlines must use the same unclipped affine flattening.
    const QRectF clip(d->outlineMapper->m_clip_rect);
    if (!clip.contains(state->matrix.mapRect(path.controlPointRect())))
        return false;
    const QVectorPath prior(a, count, types);
    if (!clip.contains(state->matrix.mapRect(prior.controlPointRect())))
        return false;
    QVarLengthArray<qreal, 128> points(n * 4);
    QVarLengthArray<QPainterPath::ElementType, 64> commands(n * 2);
    memcpy(points.data(), a + 2*first, 2*n * sizeof(qreal));
    memcpy(points.data() + 2*n, b + 2*first, 2*n * sizeof(qreal));
    memcpy(commands.data(), types + first, n * sizeof(*types));
    commands[0] = QPainterPath::MoveToElement;
    memcpy(commands.data() + n, commands.constData(), n * sizeof(*types));
    const QVectorPath patch(points.constData(), 2*n, commands.constData());
    auto *delta = d->outlineMapper->convertPath(patch);
    if (!delta)
        return false;
    RasterRecorder changes{[](int, const QSpan *, void *) {}, nullptr, {}, false, nullptr};
    d->rasterize(delta, RasterRecorder::record, static_cast<void *>(&changes), nullptr);
    if (changes.overflow || changes.spans.size() + old.spans.size() > 49152)
        return false;

    // The old flattened vertices no longer describe this entry.
    old.points.clear();
    memcpy(old.vertices.data() + 2*first, b + 2*first, 2*n * sizeof(qreal));
    if (changes.spans.isEmpty())
        return true;
    QVector<QSpan> result;

    // Merge two sorted lists of disjoint, fully covered runs. Only
    // overlaps require splitting. Coalesce touching runs so repeated
    // edits don't leave a trail of one-pixel fragments.
    auto *diff = changes.spans.data();
    const auto *stop = diff + changes.spans.size();
    result.resize(old.spans.size() + changes.spans.size());
    auto *begin = result.data(), *out = begin;
    const auto emitRun = [&](QSpan span) {
        if (out != begin && out[-1].y == span.y && out[-1].x + out[-1].len == span.x)
            out[-1].len += span.len;
        else
            *out++ = span;
    };
    const auto *src = old.spans.constData(), *endSrc = src + old.spans.size();
    while (src != endSrc && diff != stop) {
        QSpan span = *src++;
        if (span.y < diff->y) {
            *out++ = span;
            continue;
        }
        while (diff != stop && (diff->y < span.y
               || (diff->y == span.y && diff->x < span.x + span.len))) {
            const int right = diff->x + diff->len;
            if (diff->y < span.y || right <= span.x) {
                emitRun(*diff++);
                continue;
            }
            if (span.x != diff->x)
                emitRun({qMin(span.x, diff->x), ushort(qAbs(span.x - diff->x)), span.y, 255});
            const int end = span.x + span.len;
            if (right > end) {
                diff->x = short(end);
                diff->len = ushort(right - end);
                span.len = 0;
                break;
            }
            ++diff;
            span.x = short(right);
            span.len = ushort(end - right);
            if (!span.len)
                break;
        }
        if (span.len)
            emitRun(span);
    }
    while (diff != stop)
        emitRun(*diff++);
    if (src != endSrc) {
        emitRun(*src++);
        memcpy(out, src, (endSrc - src) * sizeof(QSpan));
        out += endSrc - src;
    }
    result.resize(int(out - begin));
    old.spans.swap(result);
    return true;
}

// The prefix and suffix of every closed contour identify matching edges.
// Include the common endpoint on each side of an edit. Outside the resulting
// box the changed edges form a closed loop with zero net winding.
static bool changedArea(const RasterCoverage &old, const RasterCoverage &current,
                        QRect *bounds, bool *patch)
{
    if (old.deviceBounds != current.deviceBounds || old.flags != current.flags
        || old.contours.size() != current.contours.size() || old.contours.size() > 32
        || old.points.isEmpty() || old.spans.isEmpty()
        || old.tags.count(char(QT_FT_CURVE_TAG_ON)) != old.tags.size()
        || current.tags.count(char(QT_FT_CURVE_TAG_ON)) != current.tags.size())
        return false;
    const auto *a = old.points.constData();
    const auto *b = current.points.constData();
    int first = 0, next = 0, top = INT_MAX, bottom = INT_MIN;
    int left = INT_MAX, right = INT_MIN;
    for (int c = 0; c < current.contours.size(); ++c) {
        int end = old.contours[c], last = current.contours[c];
        if (end < first || last < next || a[first].x != b[next].x || a[first].y != b[next].y
            || a[end].x != b[last].x || a[end].y != b[last].y)
            return false;
        int i = first, j = next;
        first = end + 1;
        next = last + 1;
        while (i < end && j < last && a[i+1].x == b[j+1].x && a[i+1].y == b[j+1].y) {
            ++i;
            ++j;
        }
        if (i == end && j == last)
            continue;
        while (i < end && j < last && a[end-1].x == b[last-1].x && a[end-1].y == b[last-1].y) {
            --end;
            --last;
        }
        // The two sides of an open stroke traverse the same edit in
        // opposite directions. Exclude an unchanged chain between them.
        int a0 = end, b0 = last, a1 = end, b1 = last;
        if (end - i > 128 && last - j > 128) {
            const int mid = (i + end) / 2;
            const int center = (j + last) / 2;
            const auto equal = [&](int u, int v) {
                return a[u].x == b[v].x && a[u].y == b[v].y;
            };
            for (int k = center - 16; k <= center + 16; ++k) {
                if (!equal(mid, k))
                    continue;
                a0 = a1 = mid;
                b0 = b1 = k;
                while (a0 > i && b0 > j && equal(a0 - 1, b0 - 1)) {
                    --a0;
                    --b0;
                }
                while (a1 < end && b1 < last && equal(a1 + 1, b1 + 1)) {
                    ++a1;
                    ++b1;
                }
                break;
            }
        }
        for (; i <= end; ++i) {
            left = qMin(left, a[i].x);
            right = qMax(right, a[i].x);
            top = qMin(top, a[i].y);
            bottom = qMax(bottom, a[i].y);
            if (i == a0 && a1 > a0)
                i = a1 - 1;
        }
        for (; j <= last; ++j) {
            left = qMin(left, b[j].x);
            right = qMax(right, b[j].x);
            top = qMin(top, b[j].y);
            bottom = qMax(bottom, b[j].y);
            if (j == b0 && b1 > b0)
                j = b1 - 1;
        }
    }
    if (top > bottom)
        return false;
    const int y = (top >> 6) - 1;
    const int height = (bottom >> 6) + 2 - y;
    const int x = (left >> 6) - 1;
    const int width = (right >> 6) + 2 - x;
    if (width * 4 < bounds->width() * 3 && height * 4 >= bounds->height()
        && (width * 2 < bounds->width() || old.spans.size() < 16384)) {
        *bounds = QRect(x, y, width, height).intersected(current.deviceBounds);
        *patch = !bounds->isEmpty();
        return *patch;
    }
    if (height * 4 >= bounds->height() * 3)
        return false;
    *bounds = QRect(bounds->x(), y, bounds->width(), height).intersected(current.deviceBounds);
    return !bounds->isEmpty();
}

// Replace only the affected columns. Both inputs are ordered by (y,x).
// A run straddling the patch can contribute to both unchanged sides.
static void replaceCoverage(const QRect &box, const QVector<QSpan> &previous,
                            const QVector<QSpan> &patch, QVector<QSpan> &result)
{
    const int left = box.left(), right = box.right() + 1;
    // Growing geometrically can double the working set and evict a
    // just-rendered page. Keep a little room for nearby edits instead.
    const int capacity = previous.size() + patch.size() + box.height();
    if (result.capacity() < capacity)
        result.reserve(capacity + 128);
    result.resize(capacity);
    auto *begin = result.data(), *out = begin;
    const auto *a = previous.constData(), *end = a + previous.size();
    const auto *b = patch.constData(), *stop = b + patch.size();
    const auto append = [&](QSpan span) {
        if (out != begin && out[-1].y == span.y && out[-1].x + out[-1].len == span.x
            && out[-1].coverage == span.coverage)
            out[-1].len += span.len;
        else
            *out++ = span;
    };
    for (int y = box.top(); y <= box.bottom(); ++y) {
        const auto *first = a;
        while (a != end && (a->y < y || (a->y == y && a->x + a->len <= left)))
            ++a;
        if (first != a) {
            memcpy(out, first, (a - first) * sizeof(QSpan));
            out += a - first;
        }
        if (a != end && a->y == y && a->x < left)
            append({a->x, ushort(left - a->x), a->y, a->coverage});
        while (b != stop && b->y == y)
            append(*b++);
        while (a != end && a->y == y && a->x < right) {
            const int x = a->x + a->len;
            if (x > right)
                append({short(right), ushort(x - right), a->y, a->coverage});
            ++a;
        }
    }
    if (a != end) {
        memcpy(out, a, (end - a) * sizeof(QSpan));
        out += end - a;
    }
    result.resize(int(out - begin));
}

static QByteArray &rasterScratch()
{
    static thread_local QByteArray pool;
    return pool;
}

// Each band has its own raster state. Only the caller may invoke the
// paint engine's clip and blend callbacks. Assemble bands in scan order.
static bool rasterBands(QT_FT_Outline *outline, const QRect &bounds, RasterCoverage &entry,
                        const QVector<QSpan> &previous, bool patch)
{
    struct Band {
        QVector<QSpan> spans;
        bool failed = false;
        static void append(int n, const QSpan *src, void *ptr)
        {
            auto *band = static_cast<Band *>(ptr);
            const int pos = band->spans.size();
            if (pos + n > 49152) {
                band->failed = true;
                return;
            }
            band->spans.resize(pos + n);
            memcpy(band->spans.data() + pos, src, n * sizeof(QSpan));
        }
    };
    // Large polygons with few long edges have uneven scanline density.
    // Give the workers extra bands without repeating long path walks.
    // Split long, densely subdivided contours into more jobs to balance
    // work across rows. Halve the scratch space since each job is shorter.
    const bool detailed = !patch && outline->n_contours <= 64 && outline->n_points >= 4096
            && outline->n_points <= 16384 && bounds.width() <= 1536 && bounds.height() >= 256;
    const int count = patch && bounds.width() * bounds.height() <= 65536 ? 1
            : (detailed || (outline->n_points <= 256 && bounds.height() >= 512)) ? 8 : 4;
    static thread_local Band bands[8];
    for (auto &band : bands) {
        band.failed = false;
        band.spans.resize(0);
    }
    // Keep only whole contours. A contour whose control points are
    // entirely above or below a band cannot affect its winding.
    constexpr int maxContours = 64;
    QVarLengthArray<QT_FT_Vector, 512> points;
    QT_FT_Outline reduced;
    int contoursEnd[maxContours];
    const bool tile = !patch && bounds.width() <= 512 && bounds.height() <= 320
            && outline->n_points >= 256 && outline->n_points <= 4096 && outline->n_contours <= maxContours;
    const bool coldTile = tile && rasterScratch().isEmpty();
    const bool polygonTile = tile && std::all_of(outline->tags, outline->tags + outline->n_points,
                                                 [](char tag) { return tag == QT_FT_CURVE_TAG_ON; });
    if (polygonTile || (patch && outline->n_points >= 256 && outline->n_contours <= maxContours)) {
        // Only polygon edges can be collapsed. A chain entirely
        // outside one side of the patch contributes only net winding.
        // Keep its endpoints and all edges crossing the clip intact.
        points.resize(outline->n_points);
        const int l = bounds.left() * 64, r = (bounds.right() + 1) * 64;
        const int t = bounds.top() * 64, b = (bounds.bottom() + 1) * 64;
        const auto *src = outline->points;
        const auto outside = [&](int i) {
            return (src[i].x < l) | ((src[i].x >= r) << 1)
                 | ((src[i].y < t) << 2) | ((src[i].y >= b) << 3);
        };
        int n = 0, first = 0;
        for (int c = 0; c < outline->n_contours; ++c) {
            const int end = outline->contours[c];
            if (patch) {
                // Edits already limit the vertical range. Most of the
                // unchanged stroke lies to either side of the dirty box.
                for (int i = first; i <= end; ++i) {
                    if (i != first && i != end
                        && ((src[i].x < l && src[i-1].x < l && src[i+1].x < l)
                            || (src[i].x >= r && src[i-1].x >= r && src[i+1].x >= r)))
                        continue;
                    points[n++] = src[i];
                }
            } else {
                // Compare with the last retained vertex. Skipping vertices
                // based only on their original neighbors can cut a corner.
                int retained = 0, current = outside(first);
                for (int i = first; i <= end; ++i) {
                    const int next = i < end ? outside(i + 1) : 0;
                    if (!(retained & current & next)) {
                        points[n++] = src[i];
                        retained = current;
                    }
                    current = next;
                }
            }
            contoursEnd[c] = n - 1;
            first = end + 1;
        }
        reduced = *outline;
        reduced.points = points.data();
        reduced.contours = contoursEnd;
        reduced.n_points = n;
        outline = &reduced;
    }
    int low[maxContours], high[maxContours];
    const int contours = outline->n_contours;
    const bool trim = contours > 1 && contours <= maxContours && outline->n_points >= 512;
    if (trim) {
        int first = 0;
        for (int j = 0; j < contours; ++j) {
            const int last = outline->contours[j];
            int top = outline->points[first].y, bottom = top;
            for (int k = first + 1; k <= last; ++k) {
                top = qMin(top, outline->points[k].y);
                bottom = qMax(bottom, outline->points[k].y);
            }
            low[j] = top;
            high[j] = bottom;
            first = last + 1;
        }
    }
    auto *jobs = bands;
    QAtomicInt next(0);
    // A small number of vertices can still cross each scanline many
    // times. Estimate cell visits by the sum of the edge projections.
    // Two rectangular perimeters cover most simple frames and holes.
    bool sparse = count > 1 && outline->n_points < 128 && bounds.width() <= 2048;
    if (sparse) {
        qint64 budget = 4 * 64 * (bounds.width() + bounds.height());
        int first = 0;
        for (int c = 0; c < contours && budget >= 0; ++c) {
            const int last = outline->contours[c];
            auto p = outline->points[last];
            for (int j = first; j <= last; ++j) {
                const auto q = outline->points[j];
                budget -= qAbs(qint64(q.x) - p.x) + qAbs(qint64(q.y) - p.y);
                p = q;
            }
            first = last + 1;
        }
        sparse = budget >= 0;
    }
    // A compact pool reduces first-touch faults, but each extra strip
    // walks the outline again. Keep full strips for dashed paths with
    // many contours and for long paths that exceed the span budget.
    const bool compact = !patch && contours <= maxContours && bounds.width() <= 1536
                      && outline->n_points > 2048 && outline->n_points <= 49152 / 3;
    // Disjoint shallow contours need few active edges per row. On a
    // cold pool avoid starting extra workers for those outlines. Bound
    // the total vertical travel too: a zigzag can cross each row many
    // times even when its bounding box occupies only a narrow strip.
    bool fewCrossings = false;
    if (compact && trim && contours >= 4 && rasterScratch().isEmpty()) {
        qint64 budget = qint64(12 * 64) * bounds.height();
        int first = 0;
        for (int c = 0; c < contours && budget >= 0; ++c) {
            const int end = outline->contours[c];
            auto y = outline->points[end].y;
            for (int j = first; j <= end; ++j) {
                const auto nextY = outline->points[j].y;
                budget -= qAbs(qint64(nextY) - y);
                y = nextY;
            }
            first = end + 1;
        }
        fewCrossings = budget >= 0;
    }
    // Avoid starting workers for a cold tile. On subsequent draws let
    // one worker help without touching three additional raster pools.
    runRasterBatch(sparse || coldTile ? 1 : count * 2, [&] {
        // The C rasterizer uses the pool as scratch, invokes only Band::append
        // and holds no pointers after returning. Keep a bounded pool per thread.
        auto &pool = rasterScratch();
        // Allow room for the raster worker in addition to 256 KiB of cells.
        // A sparse perimeter needs cells only at the few crossings on each row.
        // gray_convert_glyph needs at least eight rows for its block map.
        // TDenseCell contains a long and an int, doubling in size on LP64.
        constexpr int detailedBytes = (sizeof(long) == 8 ? 256 : 144) * 1024;
        // For small tiles leave room for the worker in addition to the
        // 128 KiB minimum for gray_convert_glyph's short block-map strips.
        constexpr int tileBytes = (128 + 16) * 1024;
        const int bytes = detailed ? detailedBytes : sparse ? 128 * 1024 : tile ? tileBytes
                        : compact ? (256 + 16) * 1024 : 1024 * 1024;
        for (;;) {
            const int job = next.fetchAndAddRelaxed(1);
            if (job >= count)
                break;
            const int i = count == 8 ? (job & 1 ? 4 + job / 2 : 3 - job / 2) : job;
            const int y0 = bounds.y() + bounds.height() * i / count;
            const int y1 = bounds.y() + bounds.height() * (i + 1) / count;
            // A band can emit several spans per vertex on curved strokes.
            // Reserve once on a cold band instead of growing at every flush.
            if ((compact || coldTile) && jobs[i].spans.capacity() < outline->n_points)
                jobs[i].spans.reserve(outline->n_points * (detailed ? 2 : 3));
            QT_FT_Outline slice = *outline;
            int ends[maxContours];
            if (trim) {
                const auto outside = [&](int j) { return high[j] < y0 * 64 || low[j] >= y1 * 64; };
                int first = 0, last = contours - 1;
                while (first <= last && outside(first))
                    ++first;
                if (first > last)
                    continue;
                while (outside(last))
                    --last;
                const int offset = first ? outline->contours[first - 1] + 1 : 0;
                slice.points += offset;
                slice.tags += offset;
                slice.n_contours = last - first + 1;
                slice.n_points = outline->contours[last] + 1 - offset;
                for (int j = first; j <= last; ++j)
                    ends[j - first] = outline->contours[j] - offset;
                slice.contours = ends;
            }
            if (pool.size() < bytes + 15)
                pool.resize(bytes + 15);
            QT_FT_Raster raster;
            if (qt_ft_grays_raster.raster_new(&raster)) {
                jobs[i].failed = true;
                continue;
            }
            const quintptr aligned = (quintptr(pool.data()) + 15) & ~quintptr(15);
            qt_ft_grays_raster.raster_reset(raster, reinterpret_cast<uchar *>(aligned), bytes);
            QT_FT_Raster_Params params = {};
            params.source = &slice;
            params.flags = QT_FT_RASTER_FLAG_DIRECT | QT_FT_RASTER_FLAG_CLIP
                         | QT_FT_RASTER_FLAG_AA | (sparse ? 0 : QT_FT_RASTER_FLAG_DENSE);
            params.clip_box = { bounds.x(), y0, bounds.right() + 1, y1 };
            params.gray_spans = Band::append;
            params.user = jobs + i;
            if (qt_ft_grays_raster.raster_render(raster, &params))
                jobs[i].failed = true;
            qt_ft_grays_raster.raster_done(raster);
        }
    }, tile || fewCrossings ? 1 : 3);
    int size = 0;
    for (const auto &band : bands) {
        size += band.spans.size();
        // Apply the limit per band. Otherwise a dense outline can
        // unnecessarily repeat the entire rasterization on the caller.
        if (band.failed)
            return false;
    }
    // A small patch already occupies a single buffer. Merge directly
    // from that buffer without copying it into an intermediate vector.
    if (patch && count == 1) {
        replaceCoverage(bounds, previous, bands[0].spans, entry.spans);
        return true;
    }
    const auto before = [](const QSpan &span, int y) { return span.y < y; };
    const auto begin = previous.cbegin(), end = patch ? begin : previous.cend();
    const auto head = std::lower_bound(begin, end, bounds.top(), before);
    const auto tail = std::lower_bound(head, end, bounds.bottom() + 1, before);
    size += int((head - begin) + (end - tail));
    if (size > 4 * 49152)
        return false;
    // Large outlines exceed the incremental edit limit. Retain the
    // complete scanline strips instead of copying all their spans just
    // to partition them again for parallel blending.
    if (detailed && outline->n_points > 8192 && size >= 32768) {
        Q_ASSERT(count == 8 && previous.isEmpty());
        auto &strips = entry.strips;
        strips.resize(count);
        for (int i = 0; i < count; ++i)
            strips[i].swap(bands[i].spans);
        return true;
    }
    QVector<QSpan> partial;
    auto &result = patch ? partial : entry.spans;
    result.resize(size);
    auto *dst = result.data();
    if (head != begin) {
        memcpy(dst, begin, (head - begin) * sizeof(QSpan));
        dst += head - begin;
    }
    for (const auto &band : bands) {
        if (!band.spans.isEmpty()) {
            memcpy(dst, band.spans.constData(), band.spans.size() * sizeof(QSpan));
            dst += band.spans.size();
        }
    }
    if (end != tail)
        memcpy(dst, tail, (end - tail) * sizeof(QSpan));
    if (patch)
        replaceCoverage(bounds, previous, partial, entry.spans);
    return true;
}

// Scan one copy of a repeated arc, then merge its translated spans with
// the other parts of the path. Do not paint until the entire merge succeeds.
static bool appendArcSpans(QRasterPaintEnginePrivate *d, const QVectorPath &part,
                           int copies, int step, QVector<QSpan> &result)
{
    auto *outline = d->outlineMapper->convertPath(part);
    if (!outline)
        return false;
    RasterRecorder recorder{[](int, const QSpan *, void *) {}, nullptr, {}, false, nullptr};
    d->rasterize(outline, RasterRecorder::record, static_cast<void *>(&recorder), nullptr);
    const auto &spans = recorder.spans;
    if (recorder.overflow || spans.size() * copies > 49152 - result.size())
        return false;
    if (spans.isEmpty())
        return true;

    QVector<QSpan> merged(result.size() + spans.size() * copies);
    const QSpan *old = result.constData(), *end = old + result.size();
    auto *out = merged.data();
    for (QSpan span : spans) {
        // Emit left to right even when the contour runs backwards.
        int x = span.x + qMin(0, step) * (copies - 1);
        if (x < 0 || x + qAbs(step) * (copies - 1) + span.len > d->deviceRect.right() + 1)
            return false;
        while (old != end && (old->y < span.y || (old->y == span.y && old->x < x)))
            *out++ = *old++;
        for (int j = 0; j < copies; ++j) {
            span.x = short(x);
            *out++ = span;
            x += qAbs(step);
        }
    }
    std::copy(old, end, out);
    // Overlaps or interleaved copies require a full parity scan.
    const auto *items = merged.constData();
    for (int i = 1; i < merged.size(); ++i) {
        if (items[i-1].y == items[i].y && items[i-1].x + items[i-1].len > items[i].x)
            return false;
    }
    result.swap(merged);
    return true;
}

// A horizontal chord contributes no crossings to an aliased odd-even
// fill. Close each repeated cubic with that chord and leave a horizontal
// line in its place. The independently scanned pieces must be disjoint.
static bool scanRepeatedArcs(QRasterPaintEnginePrivate *d, const QVectorPath &path, QVector<QSpan> &result)
{
    using Type = QPainterPath::ElementType;
    const Type cubic[] = { QPainterPath::MoveToElement, QPainterPath::CurveToElement,
                           QPainterPath::CurveToDataElement, QPainterPath::CurveToDataElement };
    const int count = path.elementCount();
    const auto *types = path.elements();
    const auto *points = reinterpret_cast<const QPointF *>(path.points());
    QVarLengthArray<QPointF, 256> rest;
    QVarLengthArray<Type, 256> commands;
    int first = 0;
    for (int i = 1; i + 11 < count; ++i) {
        if (types[i] != QPainterPath::CurveToElement || points[i-1].y() != points[i+2].y())
            continue;
        const qreal dx = points[i+2].x() - points[i-1].x();
        if (!(qAbs(dx) >= 1 && qAbs(dx) <= 32767) || dx != int(dx))
            continue;
        int last = i + 3;
        while (last + 2 < count && types[last] == QPainterPath::CurveToElement) {
            int j = 0;
            for (; j < 3; ++j) {
                if (points[last+j].x() != points[last+j-3].x() + dx
                    || points[last+j].y() != points[last+j-3].y())
                    break;
            }
            if (j != 3)
                break;
            last += 3;
        }
        const int copies = (last - i) / 3;
        if (copies < 4)
            continue;
        if (!first) {
            // A second contour can cut across every copy. Avoid scanning
            // the repeated runs only to discard them during the merge.
            if (std::find(types + 1, types + count, QPainterPath::MoveToElement) != types + count)
                return false;
            // Match QOutlineMapper's exact subdivision grid. With double
            // precision the nine midpoint splits preserve translation.
            const QRectF bounds = path.controlPointRect();
            if (!QRectF(d->deviceRect).contains(bounds)
                || !QRectF(d->outlineMapper->m_clip_rect).contains(bounds))
                return false;
            for (int k = 0; k < 2 * count; ++k) {
                const qreal value = path.points()[k] * 64;
                if (!(value >= 0 && value < QT_RASTER_COORD_LIMIT * 64) || value != int(value))
                    return false;
            }
        }
        const QVectorPath arc(path.points() + 2 * (i - 1), 4, cubic);
        if (!appendArcSpans(d, arc, copies, int(dx), result))
            return false;
        rest.append(points + first, i - first);
        commands.append(types + first, i - first);
        rest.append(points[last - 1]);
        commands.append(QPainterPath::LineToElement);
        first = last;
        i = last - 1;
    }
    if (!first || result.isEmpty())
        return false;
    rest.append(points + first, count - first);
    commands.append(types + first, count - first);
    const QVectorPath remainder(reinterpret_cast<const qreal *>(rest.constData()), rest.size(), commands.constData());
    return appendArcSpans(d, remainder, 1, 0, result);
}

// Integer translation preserves coverage unless the device cut the outline.
// Clipped entries require identical device bounds and zero translation.
static void rasterizeShape(QRasterPaintEnginePrivate *d, const QVectorPath &path,
                           ProcessSpans blend, void *data, const QRasterPaintEngineState *state)
{
    const bool aa = state->flags.antialiased;
    const bool legacy = state->flags.legacy_rounding;
    const bool preserveBatches = blend && blend != qt_span_clip
            && static_cast<QSpanData *>(data)->type != QSpanData::Solid;
    const int options = (aa ? 0x10000 : 0) | (legacy ? 0x20000 : 0) | (preserveBatches ? 0x40000 : 0);
    QRect bounds = d->deviceRect;
    // Gradient and texture fetchers can round differently when a span
    // batch starts at a different sample. Preserve their original batching.
    const bool canSplit = aa && blend && !preserveBatches;
    // Small repeated shapes are cheaper to cache once against the device
    // and replay at different offsets, including across the clip boundary.
    if (canSplit && blend == qt_span_fill_clipRect && path.elementCount() >= 32) {
        const QRect clipped = bounds.intersected(static_cast<QSpanData *>(data)->clip->clipRect);
        if (clipped.height() >= 96 && qint64(clipped.width()) * clipped.height() >= 65536)
            bounds = clipped;
    }
    const int count = path.elementCount();
    const bool keepSource = count >= 24 && count <= 4096 && path.elements()
                            && state->matrix.isAffine() && blend;
    // Affine copies often have distinct subpixel phases, defeating integer
    // translation reuse. Look up small curved fills by their exact source.
    const bool affineCurve = canSplit && count >= 4 && count < 24 && path.elements()
            && (path.hints() & QVectorPath::CurvedShapeMask)
            && state->matrix.type() >= QTransform::TxRotate && state->matrix.isAffine();
    static thread_local QRasterNodeCache<uint, RasterCoverage> curves(1024 * 1024);
    uint key = 0;
    const auto matchesSource = [&](const RasterCoverage &entry) {
        return entry.elements.size() == count && entry.pathHints == path.hints()
                && (entry.flags & 0x70000) == options && entry.deviceBounds == bounds
                && entry.matrix == state->matrix
                && !memcmp(entry.elements.constData(), path.elements(), count * sizeof(*path.elements()))
                && !memcmp(entry.vertices.constData(), path.points(), 2 * count * sizeof(qreal));
    };
    if (affineCurve) {
        key = qHashBits(path.points(), 2 * count * sizeof(qreal), qHash(state->matrix));
        if (const auto *hit = curves.object(key)) {
            if (matchesSource(*hit)) {
                hit->replay(blend, data, 0, 0);
                return;
            }
        }
    }
    struct Pool { RasterCoverage entries[8]; unsigned next = 0; };
    static thread_local Pool pool;
    if (keepSource) {
        for (unsigned i = 1; i <= 8; ++i) {
            const auto &entry = pool.entries[(pool.next - i) & 7];
            if (matchesSource(entry)) {
                entry.replay(blend, data, 0, 0);
                return;
            }
        }
    }
    const auto saveSource = [&](RasterCoverage &entry) {
        entry.vertices = QVector<qreal>(path.points(), path.points() + 2 * count);
        entry.elements = QVector<QPainterPath::ElementType>(path.elements(), path.elements() + count);
        entry.matrix = state->matrix;
        entry.deviceBounds = bounds;
        entry.pathHints = path.hints();
    };
    const auto store = [](RasterCoverage &&entry) {
        pool.entries[pool.next++ & 7] = std::move(entry);
        // Evict large entries before the per-thread working set exceeds 3 MiB.
        qsizetype bytes = 0;
        for (unsigned i = 1; i <= 8; ++i) {
            auto &item = pool.entries[(pool.next - i) & 7];
            bytes += item.points.capacity() * sizeof(QT_FT_Vector) + item.spans.capacity() * sizeof(QSpan)
                   + (item.contours.capacity() + item.batchSizes.capacity()) * sizeof(int) + item.tags.capacity()
                   + item.vertices.capacity() * sizeof(qreal) + item.elements.capacity() * sizeof(QPainterPath::ElementType);
            for (const auto &strip : qAsConst(item.strips))
                bytes += strip.capacity() * sizeof(QSpan);
            if (bytes > 3 * 1024 * 1024)
                item = RasterCoverage();
        }
    };
    if (keepSource && !aa && !legacy && !preserveBatches && blend != qt_span_clip
        && !path.hasWindingFill()) {
        auto &last = pool.entries[(pool.next - 1) & 7];
        if (updateParity(d, path, last, state)) {
            if (!last.spans.isEmpty())
                last.replay(blend, data, 0, 0);
            return;
        }
        if (sizeof(qreal) == sizeof(double) && count < 256 && path.isCurved()
            && state->matrix.isIdentity() && blend != qt_span_fill_clipped) {
            RasterCoverage arcs;
            if (scanRepeatedArcs(d, path, arcs.spans)) {
                saveSource(arcs);
                arcs.flags = QT_FT_OUTLINE_EVEN_ODD_FILL;
                arcs.opaque = true;
                arcs.replay(blend, data, 0, 0);
                store(std::move(arcs));
                return;
            }
        }
    }
    auto *o = d->outlineMapper->convertPath(path);
    if (!o || !blend)
        return;
    if (o->n_points < 4 || o->n_points > 65536 || o->n_contours < 1) {
        d->rasterize(o, blend, data, nullptr);
        return;
    }
    if (affineCurve && o->n_points <= 128) {
        RasterRecorder recorder{blend, data, {}, false, nullptr};
        d->rasterize(o, RasterRecorder::record, &recorder, nullptr);
        if (!recorder.overflow && !recorder.spans.isEmpty() && recorder.spans.capacity() <= 1024) {
            const int bytes = recorder.spans.capacity() * sizeof(QSpan) + sizeof(RasterCoverage) + 192
                    + count * (2 * sizeof(qreal) + sizeof(*path.elements()));
            auto *entry = curves.allocate(key, bytes);
            entry->flags = options;
            entry->deviceBounds = bounds;
            entry->matrix = state->matrix;
            entry->pathHints = path.hints();
            entry->vertices = QVector<qreal>(path.points(), path.points() + 2 * count);
            entry->elements = QVector<QPainterPath::ElementType>(path.elements(), path.elements() + count);
            entry->spans.swap(recorder.spans);
        }
        return;
    }
    // Rotated instances normally land on distinct subpixel phases. Keep
    // an exact source hit, but skip recording one-use coverage masks.
    if (aa && o->n_points < 128 && state->matrix.type() >= QTransform::TxRotate
        && state->matrix.isAffine() && (state->matrix.dx() != std::floor(state->matrix.dx())
                                     || state->matrix.dy() != std::floor(state->matrix.dy()))) {
        struct DirectSpans {
            ProcessSpans blend;
            void *data;

            static void draw(int n, const QSpan *spans, void *context)
            {
                const auto *out = static_cast<DirectSpans *>(context);
                if (!paintSolidRuns(false, spans, n, out->blend, out->data, 0, 0))
                    out->blend(n, spans, out->data);
            }
        } out = { blend, data };
        d->rasterize(o, DirectSpans::draw, &out, nullptr);
        return;
    }
    const int x = int(o->points[0].x / 64);
    const int y = int(o->points[0].y / 64);
    const int mode = o->flags | options;
    bool inside = true;
    const int l = bounds.x() * 64, t = bounds.y() * 64;
    const int r = (bounds.right()+1) * 64, b = (bounds.bottom()+1) * 64;
    for (int i = 0; i < o->n_points; ++i) {
        const auto &p = o->points[i];
        if (p.x < l || p.y < t || p.x >= r || p.y >= b) {
            inside = false;
            break;
        }
    }

    for (unsigned i = 1; i <= 8; ++i) {
        const auto &entry = pool.entries[(pool.next - i) & 7];
        if ((inside ? entry.clippedBounds.isNull()
                    : (entry.x == x && entry.y == y && entry.clippedBounds == bounds))
            && entry.matches(*o, mode, x - entry.x, y - entry.y)) {
            entry.replay(blend, data, x - entry.x, y - entry.y);
            return;
        }
    }
    RasterCoverage entry;
    if (keepSource) {
        saveSource(entry);
    }
    entry.points.resize(o->n_points);
    memcpy(entry.points.data(), o->points, o->n_points * sizeof(QT_FT_Vector));
    entry.contours.resize(o->n_contours);
    memcpy(entry.contours.data(), o->contours, o->n_contours * sizeof(int));
    entry.tags = QByteArray(o->tags, o->n_points);
    entry.x = x;
    entry.y = y;
    entry.flags = mode;
    entry.opaque = !aa;
    if (!inside)
        entry.clippedBounds = bounds;
    RasterRecorder recorder{blend, data, {}, false, preserveBatches ? &entry.batchSizes : nullptr};
    auto visible = d->outlineMapper->controlPointRect.toAlignedRect().intersected(bounds);
    recorder.opaque = !aa && !preserveBatches;
    const bool split = canSplit && o->n_points >= 32 && visible.height() >= 96
                    && visible.width() <= 4096 && qint64(visible.width()) * visible.height() >= 65536;
    QVector<QSpan> previous;
    bool patch = false;
    if (split) {
        entry.deviceBounds = bounds;
        for (unsigned i = 1; i <= 2 && o->n_points <= 8192; ++i) {
            const auto &prior = pool.entries[(pool.next - i) & 7];
            QRect dirty = visible;
            if (changedArea(prior, entry, &dirty, &patch)) {
                visible = dirty;
                previous = prior.spans;
                break;
            }
        }
    }
    if (patch) {
        // Reuse the storage about to be evicted, never the entry being
        // read. Clear its key before any potentially reentrant replay.
        auto &oldest = pool.entries[pool.next & 7];
        if (oldest.spans.capacity() <= 2 * previous.size() && oldest.spans.isDetached()) {
            entry.spans.swap(oldest.spans);
            oldest = RasterCoverage();
        }
    }
    if (split && rasterBands(o, visible, entry, previous, patch)) {
        if (entry.spans.isEmpty() && entry.strips.isEmpty())
            return;
        entry.replay(blend, data, 0, 0);
        recorder.spans.swap(entry.spans);
    } else {
        if (bounds != d->deviceRect) {
            // The fallback rasterizer clips to the device, not the painter.
            // Its spans may only be replayed with the full device bounds.
            entry.deviceBounds = d->deviceRect;
            entry.clippedBounds = d->deviceRect;
        }
        if (!aa && o->n_points >= 256)
            recorder.spans.reserve(qMin(16384, o->n_points * 3));
        d->rasterize(o, RasterRecorder::record, static_cast<void *>(&recorder), nullptr);
    }
    if (!recorder.overflow && (!recorder.spans.isEmpty() || !entry.strips.isEmpty())
        && recorder.spans.size() <= 4 * 49152) {
        entry.spans.swap(recorder.spans);
        store(std::move(entry));
    }
}
} // namespace

enum LineDrawMode {
    LineDrawClipped,
    LineDrawNormal,
    LineDrawIncludeLastPixel
};

static void drawEllipse_midpoint_i(const QRect &rect, const QRect &clip,
                                   ProcessSpans pen_func, ProcessSpans brush_func,
                                   QSpanData *pen_data, QSpanData *brush_data);

struct QRasterFloatPoint {
    qreal x;
    qreal y;
};

#ifdef QT_DEBUG_DRAW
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
#endif

static void qt_ft_outline_move_to(qfixed x, qfixed y, void *data)
{
    ((QOutlineMapper *) data)->moveTo(QPointF(qt_fixed_to_real(x), qt_fixed_to_real(y)));
}

static void qt_ft_outline_line_to(qfixed x, qfixed y, void *data)
{
    ((QOutlineMapper *) data)->lineTo(QPointF(qt_fixed_to_real(x), qt_fixed_to_real(y)));
}

static void qt_ft_outline_cubic_to(qfixed c1x, qfixed c1y,
                             qfixed c2x, qfixed c2y,
                             qfixed ex, qfixed ey,
                             void *data)
{
    ((QOutlineMapper *) data)->curveTo(QPointF(qt_fixed_to_real(c1x), qt_fixed_to_real(c1y)),
                                       QPointF(qt_fixed_to_real(c2x), qt_fixed_to_real(c2y)),
                                       QPointF(qt_fixed_to_real(ex), qt_fixed_to_real(ey)));
}


#if !defined(QT_NO_DEBUG) && 0
static void qt_debug_path(const QPainterPath &path)
{
    const char *names[] = {
        "MoveTo     ",
        "LineTo     ",
        "CurveTo    ",
        "CurveToData"
    };

    fprintf(stderr,"\nQPainterPath: elementCount=%d\n", path.elementCount());
    for (int i=0; i<path.elementCount(); ++i) {
        const QPainterPath::Element &e = path.elementAt(i);
        Q_ASSERT(e.type >= 0 && e.type <= QPainterPath::CurveToDataElement);
        fprintf(stderr," - %3d:: %s, (%.2f, %.2f)\n", i, names[e.type], e.x, e.y);
    }
}
#endif

// QRect::normalized() will change the width/height of the rectangle due to
// its incusive-integer definition of left/right vs width. This is not
// something we want to change in QRect as that would potentially introduce
// regressions all over the place, so we implement a straightforward
// normalized here. QRectF already does this, so QRectF::normalized() is ok to
// use.
static QRect qrect_normalized(const QRect &rect)
{
    int x, y, w, h;
    if (Q_UNLIKELY(rect.width() < 0)) {
        x = rect.x() + rect.width();
        w = -rect.width();
    } else {
        x = rect.x();
        w = rect.width();
    }

    if (Q_UNLIKELY(rect.height() < 0)) {
        y = rect.y() + rect.height();
        h = -rect.height();
    } else {
        y = rect.y();
        h = rect.height();
    }

    return QRect(x, y, w, h);
}


QRasterPaintEnginePrivate::QRasterPaintEnginePrivate() :
    QPaintEngineExPrivate(),
    cachedLines(0)
{
}


/*!
    \class QRasterPaintEngine
    \preliminary
    \ingroup qws
    \inmodule QtGui
    \since 4.2

    \brief The QRasterPaintEngine class enables hardware acceleration
    of painting operations in Qt for Embedded Linux.

    Note that this functionality is only available in
    Qt for Embedded Linux.

    In Qt for Embedded Linux, painting is a pure software
    implementation. But starting with Qt 4.2, it is
    possible to add an accelerated graphics driver to take advantage
    of available hardware resources.

    Hardware acceleration is accomplished by creating a custom screen
    driver, accelerating the copying from memory to the screen, and
    implementing a custom paint engine accelerating the various
    painting operations. Then a custom paint device and a custom
    window surface must be implemented to make
    Qt for Embedded Linux aware of the accelerated driver.

    \note The QRasterPaintEngine class does not support 8-bit images.
    Instead, they need to be converted to a supported format, such as
    QImage::Format_ARGB32_Premultiplied.

    \sa QPaintEngine
*/

/*!
    \fn QPaintEngine::Type QRasterPaintEngine::type() const
    \reimp
*/

/*!
    \typedef QSpan
    \relates QRasterPaintEngine

    A struct equivalent to QT_FT_Span, containing a position (x,
    y), the span's length in pixels and its color/coverage (a value
    ranging from 0 to 255).
*/

/*!
    \since 4.5

    Creates a raster based paint engine for operating on the given
    \a device, with the complete set of \l
    {QPaintEngine::PaintEngineFeature}{paint engine features and
    capabilities}.
*/
QRasterPaintEngine::QRasterPaintEngine(QPaintDevice *device)
    : QPaintEngineEx(*(new QRasterPaintEnginePrivate))
{
    d_func()->device = device;
    init();
}

/*!
    \internal
*/
QRasterPaintEngine::QRasterPaintEngine(QRasterPaintEnginePrivate &dd, QPaintDevice *device)
    : QPaintEngineEx(dd)
{
    d_func()->device = device;
    init();
}

void QRasterPaintEngine::init()
{
    Q_D(QRasterPaintEngine);


#ifdef Q_OS_WIN
    d->hdc = 0;
#endif

    // The antialiasing raster.
    d->grayRaster.reset(new QT_FT_Raster);
    Q_CHECK_PTR(d->grayRaster.data());
    if (qt_ft_grays_raster.raster_new(d->grayRaster.data()))
        QT_THROW(std::bad_alloc()); // an error creating the raster is caused by a bad malloc


    d->rasterizer.reset(new QRasterizer);
    d->rasterBuffer.reset(new QRasterBuffer());
    d->outlineMapper.reset(new QOutlineMapper);
    d->outlinemapper_xform_dirty = true;

    d->basicStroker.setMoveToHook(qt_ft_outline_move_to);
    d->basicStroker.setLineToHook(qt_ft_outline_line_to);
    d->basicStroker.setCubicToHook(qt_ft_outline_cubic_to);

    d->baseClip.reset(new QClipData(d->device->height()));
    d->baseClip->setClipRect(QRect(0, 0, d->device->width(), d->device->height()));

    d->image_filler.init(d->rasterBuffer.data(), this);
    d->image_filler.type = QSpanData::Texture;

    d->image_filler_xform.init(d->rasterBuffer.data(), this);
    d->image_filler_xform.type = QSpanData::Texture;

    d->solid_color_filler.init(d->rasterBuffer.data(), this);
    d->solid_color_filler.type = QSpanData::Solid;

    d->deviceDepth = d->device->depth();

    d->mono_surface = false;
    gccaps &= ~PorterDuff;

    QImage::Format format = QImage::Format_Invalid;

    switch (d->device->devType()) {
    case QInternal::Pixmap:
        qWarning("QRasterPaintEngine: unsupported for pixmaps...");
        break;
    case QInternal::Image:
        format = d->rasterBuffer->prepare(static_cast<QImage *>(d->device));
        break;
    default:
        qWarning("QRasterPaintEngine: unsupported target device %d\n", d->device->devType());
        d->device = nullptr;
        return;
    }

    switch (format) {
    case QImage::Format_MonoLSB:
    case QImage::Format_Mono:
        d->mono_surface = true;
        break;
    default:
        if (QImage::toPixelFormat(format).alphaUsage() == QPixelFormat::UsesAlpha)
            gccaps |= PorterDuff;
        break;
    }
}


/*!
    Destroys this paint engine.
*/
QRasterPaintEngine::~QRasterPaintEngine()
{
    Q_D(QRasterPaintEngine);

    qt_ft_grays_raster.raster_done(*d->grayRaster.data());
}

/*!
    \reimp
*/
bool QRasterPaintEngine::begin(QPaintDevice *device)
{
    Q_D(QRasterPaintEngine);

    if (device->devType() == QInternal::Pixmap) {
        QPixmap *pixmap = static_cast<QPixmap *>(device);
        QPlatformPixmap *pd = pixmap->handle();
        if (pd->classId() == QPlatformPixmap::RasterClass || pd->classId() == QPlatformPixmap::BlitterClass)
            d->device = pd->buffer();
    } else {
        d->device = device;
    }

    // Make sure QPaintEngine::paintDevice() returns the proper device.
    d->pdev = d->device;

    Q_ASSERT(d->device->devType() == QInternal::Image
             || d->device->devType() == QInternal::CustomRaster);

    d->systemStateChanged();

    QRasterPaintEngineState *s = state();
    ensureOutlineMapper();
    d->outlineMapper->m_clip_rect = d->deviceRect;

    if (d->outlineMapper->m_clip_rect.width() > QT_RASTER_COORD_LIMIT)
        d->outlineMapper->m_clip_rect.setWidth(QT_RASTER_COORD_LIMIT);
    if (d->outlineMapper->m_clip_rect.height() > QT_RASTER_COORD_LIMIT)
        d->outlineMapper->m_clip_rect.setHeight(QT_RASTER_COORD_LIMIT);

    d->rasterizer->setClipRect(d->deviceRect);

    s->penData.init(d->rasterBuffer.data(), this);
    s->penData.setup(s->pen.brush(), s->intOpacity, s->composition_mode);
    s->stroker = &d->basicStroker;
    d->basicStroker.setClipRect(d->deviceRect);

    s->brushData.init(d->rasterBuffer.data(), this);
    s->brushData.setup(s->brush, s->intOpacity, s->composition_mode);

    d->rasterBuffer->compositionMode = QPainter::CompositionMode_SourceOver;

    setDirty(DirtyBrushOrigin);

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::begin(" << (void *) device
             << ") devType:" << device->devType()
             << "devRect:" << d->deviceRect;
    if (d->baseClip) {
        dumpClip(d->rasterBuffer->width(), d->rasterBuffer->height(), &*d->baseClip);
    }
#endif

    if (d->mono_surface)
        d->glyphCacheFormat = QFontEngine::Format_Mono;
#if defined(Q_OS_WIN)
    else if (clearTypeFontsEnabled())
#else
    else if (false)
#endif
    {
        QImage::Format format = static_cast<QImage *>(d->device)->format();
        if (format == QImage::Format_ARGB32_Premultiplied || format == QImage::Format_RGB32)
            d->glyphCacheFormat = QFontEngine::Format_A32;
        else
            d->glyphCacheFormat = QFontEngine::Format_A8;
    } else
        d->glyphCacheFormat = QFontEngine::Format_A8;

    setActive(true);
    return true;
}

/*!
    \reimp
*/
bool QRasterPaintEngine::end()
{
#ifdef QT_DEBUG_DRAW
    Q_D(QRasterPaintEngine);
    qDebug() << "QRasterPaintEngine::end devRect:" << d->deviceRect;
    if (d->baseClip) {
        dumpClip(d->rasterBuffer->width(), d->rasterBuffer->height(), &*d->baseClip);
    }
#endif

    return true;
}

/*!
    \internal
*/
void QRasterPaintEngine::updateMatrix(const QTransform &matrix)
{
    QRasterPaintEngineState *s = state();
    // FALCON: get rid of this line, see drawImage call below.
    s->matrix = matrix;
    s->flags.tx_noshear = qt_scaleForTransform(s->matrix, &s->txscale);

    ensureOutlineMapper();
}



QRasterPaintEngineState::~QRasterPaintEngineState()
{
    if (flags.has_clip_ownership)
        delete clip;
}


QRasterPaintEngineState::QRasterPaintEngineState()
{
    stroker = nullptr;

    fillFlags = 0;
    strokeFlags = 0;
    pixmapFlags = 0;

    intOpacity = 256;

    txscale = 1.;

    flags.fast_pen = true;
    flags.non_complex_pen = false;
    flags.antialiased = false;
    flags.bilinear = false;
    flags.legacy_rounding = false;
    flags.fast_text = true;
    flags.tx_noshear = true;
    flags.fast_images = true;

    clip = nullptr;
    flags.has_clip_ownership = false;

    dirty = 0;
}

QRasterPaintEngineState::QRasterPaintEngineState(QRasterPaintEngineState &s)
    : QPainterState(s)
    , lastPen(s.lastPen)
    , penData(s.penData)
    , stroker(s.stroker)
    , strokeFlags(s.strokeFlags)
    , lastBrush(s.lastBrush)
    , brushData(s.brushData)
    , fillFlags(s.fillFlags)
    , pixmapFlags(s.pixmapFlags)
    , intOpacity(s.intOpacity)
    , txscale(s.txscale)
    , clip(s.clip)
    , dirty(s.dirty)
    , flag_bits(s.flag_bits)
{
    brushData.tempImage = nullptr;
    penData.tempImage = nullptr;
    flags.has_clip_ownership = false;
}

/*!
    \internal
*/
QPainterState *QRasterPaintEngine::createState(QPainterState *orig) const
{
    QRasterPaintEngineState *s;
    if (!orig)
        s = new QRasterPaintEngineState();
    else
        s = new QRasterPaintEngineState(*static_cast<QRasterPaintEngineState *>(orig));

    return s;
}

/*!
    \internal
*/
void QRasterPaintEngine::setState(QPainterState *s)
{
    Q_D(QRasterPaintEngine);
    QPaintEngineEx::setState(s);
    QRasterPaintEngineState *t = state();
    if (t->clip && t->clip->enabled != t->clipEnabled) {
        // Since we do not "detach" clipdata when changing only enabled state, we need to resync state here
        t->clip->enabled = t->clipEnabled;
    }
    d->rasterBuffer->compositionMode = s->composition_mode;
}

/*!
    \fn QRasterPaintEngineState *QRasterPaintEngine::state()
    \internal
*/

/*!
    \fn const QRasterPaintEngineState *QRasterPaintEngine::state() const
    \internal
*/

/*!
    \internal
*/
void QRasterPaintEngine::penChanged()
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::penChanged():" << state()->pen;
#endif
    QRasterPaintEngineState *s = state();
    Q_ASSERT(s);
    s->strokeFlags |= DirtyPen;
    s->dirty |= DirtyPen;
}

/*!
    \internal
*/
void QRasterPaintEngine::updatePen(const QPen &pen)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::updatePen():" << s->pen;
#endif

    Qt::PenStyle pen_style = qpen_style(pen);

    s->lastPen = pen;
    s->strokeFlags = 0;

    s->penData.clip = d->clip();
    s->penData.setup(pen_style == Qt::NoPen ? QBrush() : pen.brush(), s->intOpacity, s->composition_mode);

    if (s->strokeFlags & QRasterPaintEngine::DirtyTransform
        || pen.brush().transform().type() >= QTransform::TxNone) {
        d->updateMatrixData(&s->penData, pen.brush(), s->matrix);
    }

    // Slightly ugly handling of an uncommon case... We need to change
    // the pen because it is reused in draw_midpoint to decide dashed
    // or non-dashed.
    if (pen_style == Qt::CustomDashLine && pen.dashPattern().size() == 0) {
        pen_style = Qt::SolidLine;
        s->lastPen.setStyle(Qt::SolidLine);
    }

    d->basicStroker.setJoinStyle(qpen_joinStyle(pen));
    d->basicStroker.setCapStyle(qpen_capStyle(pen));
    d->basicStroker.setMiterLimit(pen.miterLimit());

    qreal penWidth = qpen_widthf(pen);
    if (penWidth == 0)
        d->basicStroker.setStrokeWidth(1);
    else
        d->basicStroker.setStrokeWidth(penWidth);

    if(pen_style == Qt::SolidLine) {
        s->stroker = &d->basicStroker;
    } else if (pen_style != Qt::NoPen) {
        if (!d->dashStroker)
            d->dashStroker.reset(new QDashStroker(&d->basicStroker));
        if (qt_pen_is_cosmetic(pen, s->renderHints)) {
            d->dashStroker->setClipRect(d->deviceRect);
        } else {
            // ### I've seen this inverted devrect multiple places now...
            QRectF clipRect = s->matrix.inverted().mapRect(QRectF(d->deviceRect));
            d->dashStroker->setClipRect(clipRect);
        }
        d->dashStroker->setDashPattern(pen.dashPattern());
        d->dashStroker->setDashOffset(pen.dashOffset());
        s->stroker = d->dashStroker.data();
    } else {
        s->stroker = nullptr;
    }

    ensureRasterState(); // needed because of tx_noshear...
    bool cosmetic = qt_pen_is_cosmetic(pen, s->renderHints);
    s->flags.fast_pen = pen_style > Qt::NoPen
            && s->penData.blend
            && ((cosmetic && penWidth <= 1)
                || (!cosmetic && (s->flags.tx_noshear || !s->flags.antialiased) && penWidth * s->txscale <= 1));

    s->flags.non_complex_pen = qpen_capStyle(s->lastPen) <= Qt::SquareCap && s->flags.tx_noshear;

    s->strokeFlags = 0;
}



/*!
    \internal
*/
void QRasterPaintEngine::brushOriginChanged()
{
    QRasterPaintEngineState *s = state();
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::brushOriginChanged()" << s->brushOrigin;
#endif

    s->fillFlags |= DirtyBrushOrigin;
}


/*!
    \internal
*/
void QRasterPaintEngine::brushChanged()
{
    QRasterPaintEngineState *s = state();
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::brushChanged():" << s->brush;
#endif
    s->fillFlags |= DirtyBrush;
}




/*!
    \internal
*/
void QRasterPaintEngine::updateBrush(const QBrush &brush)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::updateBrush()" << brush;
#endif
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
    // must set clip prior to setup, as setup uses it...
    s->brushData.clip = d->clip();
    s->brushData.setup(brush, s->intOpacity, s->composition_mode);
    if (s->fillFlags & DirtyTransform
        || brush.transform().type() >= QTransform::TxNone)
        d_func()->updateMatrixData(&s->brushData, brush, d->brushMatrix());
    s->lastBrush = brush;
    s->fillFlags = 0;
}

void QRasterPaintEngine::updateOutlineMapper()
{
    Q_D(QRasterPaintEngine);
    d->outlineMapper->setMatrix(state()->matrix);
}

void QRasterPaintEngine::updateRasterState()
{
    QRasterPaintEngineState *s = state();

    if (s->dirty & DirtyTransform)
        updateMatrix(s->matrix);

    if (s->dirty & (DirtyPen|DirtyCompositionMode|DirtyOpacity)) {
        const QPainter::CompositionMode mode = s->composition_mode;
        s->flags.fast_text = (s->penData.type == QSpanData::Solid)
                       && s->intOpacity == 256
                       && (mode == QPainter::CompositionMode_SourceOver
                           || (mode == QPainter::CompositionMode_Source
                               && s->penData.solidColor.isOpaque()));
    }

    s->dirty = 0;
}


/*!
    \internal
*/
void QRasterPaintEngine::opacityChanged()
{
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::opacityChanged()" << s->opacity;
#endif

    s->fillFlags |= DirtyOpacity;
    s->strokeFlags |= DirtyOpacity;
    s->pixmapFlags |= DirtyOpacity;
    s->dirty |= DirtyOpacity;
    s->intOpacity = (int) (s->opacity * 256);
}

/*!
    \internal
*/
void QRasterPaintEngine::compositionModeChanged()
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::compositionModeChanged()" << s->composition_mode;
#endif

    s->fillFlags |= DirtyCompositionMode;
    s->dirty |= DirtyCompositionMode;

    s->strokeFlags |= DirtyCompositionMode;
    d->rasterBuffer->compositionMode = s->composition_mode;

    d->recalculateFastImages();
}

/*!
    \internal
*/
void QRasterPaintEngine::renderHintsChanged()
{
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::renderHintsChanged()" << Qt::hex << s->renderHints;
#endif

    bool was_aa = s->flags.antialiased;
    bool was_bilinear = s->flags.bilinear;

    s->flags.antialiased = bool(s->renderHints & QPainter::Antialiasing);
#if QT_DEPRECATED_SINCE(5, 14)
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    if (s->renderHints & QPainter::HighQualityAntialiasing)
        s->flags.antialiased = true;
QT_WARNING_POP
#endif
    s->flags.bilinear = bool(s->renderHints & QPainter::SmoothPixmapTransform);
    s->flags.legacy_rounding = !bool(s->renderHints & QPainter::Antialiasing) && bool(s->renderHints & QPainter::Qt4CompatiblePainting);

    if (was_aa != s->flags.antialiased)
        s->strokeFlags |= DirtyHints;

    if (was_bilinear != s->flags.bilinear) {
        s->strokeFlags |= DirtyPen;
        s->fillFlags |= DirtyBrush;
    }

    Q_D(QRasterPaintEngine);
    d->recalculateFastImages();
}

/*!
    \internal
*/
void QRasterPaintEngine::transformChanged()
{
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::transformChanged()" << s->matrix;
#endif

    s->fillFlags |= DirtyTransform;
    s->strokeFlags |= DirtyTransform;

    s->dirty |= DirtyTransform;

    Q_D(QRasterPaintEngine);
    d->recalculateFastImages();
}

/*!
    \internal
*/
void QRasterPaintEngine::clipEnabledChanged()
{
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::clipEnabledChanged()" << s->clipEnabled;
#endif

    if (s->clip) {
        s->clip->enabled = s->clipEnabled;
        s->fillFlags |= DirtyClipEnabled;
        s->strokeFlags |= DirtyClipEnabled;
        s->pixmapFlags |= DirtyClipEnabled;
    }
}

#if QT_CONFIG(thread)
// Isolate synchronous raster work from application tasks that may be
// waiting on the GUI thread. Never queue jobs when the pool is busy.
class RasterThreadPool : public QThreadPool
{
public:
    RasterThreadPool();
};
Q_GLOBAL_STATIC(RasterThreadPool, rasterThreadPool)

RasterThreadPool::RasterThreadPool()
{
    setMaxThreadCount(qBound(1, maxThreadCount() - 1, 7));
    // Drain idle workers before the system starts unloading platform DLLs.
    qAddPostRoutine([] {
        if (rasterThreadPool.exists())
            rasterThreadPool()->waitForDone();
    });
}
#endif

template <typename Render>
static void runRasterBatch(int count, const Render &render, int workerLimit)
{
#if QT_CONFIG(thread)
    if (count >= 8 && QCoreApplication::instance() && !QCoreApplication::closingDown()) {
        if (auto *pool = rasterThreadPool()) {
            QSemaphore done;
            int workers = 0;
            const auto work = [render, &done] {
                render();
                done.release();
            };
            while (workers < workerLimit && pool->tryStart(work))
                ++workers;
            render();
            done.acquire(workers);
            return;
        }
    }
#else
    Q_UNUSED(count);
    Q_UNUSED(workerLimit);
#endif
    render();
}

// Each worker owns complete scanlines. No painter state or clip may be
// changed while these synchronous jobs are running.
template <typename Render>
static void rasterRows(int height, const Render &render, int workerLimit = 3)
{
    QAtomicInt next(0);
    const int step = (height + 7) / 8;
    runRasterBatch(8, [&] {
        for (;;) {
            const int y = next.fetchAndAddRelaxed(step);
            if (y >= height)
                break;
            render(y, qMin(step, height - y));
        }
    }, workerLimit);
}

static bool separateBuffers(const QRasterBuffer *dst, const uchar *src, qsizetype stride, int height)
{
    const quintptr a = quintptr(dst->buffer()), b = quintptr(src);
    if (stride <= 0 || dst->bytesPerLine() <= 0)
        return false;
    return a <= b ? b - a >= quintptr(dst->bytesPerLine()) * dst->height()
                  : a - b >= quintptr(stride) * height;
}

void qt_parallelTextureSpans(int count, const QSpan *spans, QSpanData *data, ProcessSpans render)
{
    const auto &tex = data->texture;
    auto *dst = data->rasterBuffer;
    const auto native = [](QImage::Format f) {
        return f == QImage::Format_RGB32 || f == QImage::Format_ARGB32_Premultiplied;
    };
    if (native(tex.format) && native(dst->format)
            && separateBuffers(dst, tex.imageData, tex.bytesPerLine, tex.height)) {
        qint64 pixels = 0;
        bool ordered = true;
        for (int i = 0; i < count; ++i) {
            pixels += spans[i].len;
            if (i && spans[i].y < spans[i-1].y) {
                ordered = false;
                break;
            }
        }
        if (ordered && pixels >= 98304 && spans[count-1].y - spans[0].y >= 32) {
            // Do not split adjacent spans: fetchers share their sampling origin.
            const auto boundary = [=](int i) {
                while (i > 0 && i < count && spans[i].y == spans[i-1].y)
                    ++i;
                return i;
            };
            rasterRows(count, [=](int start, int length) {
                const int first = boundary(start);
                const int last = boundary(start + length);
                if (last > first)
                    render(last - first, spans + first, data);
            });
            return;
        }
    }
    render(count, spans, data);
}

void QRasterPaintEnginePrivate::drawImage(const QPointF &pt,
                                          const QImage &img,
                                          SrcOverBlendFunc func,
                                          const QRect &clip,
                                          int alpha,
                                          const QRect &sr)
{
    if (alpha == 0 || !clip.isValid())
        return;
    if (pt.x() > qreal(clip.right()) || pt.y() > qreal(clip.bottom()))
        return;
    if ((pt.x() + img.width()) < qreal(clip.left()) || (pt.y() + img.height()) < qreal(clip.top()))
        return;

    Q_ASSERT(img.depth() >= 8);

    qsizetype srcBPL = img.bytesPerLine();
    const uchar *srcBits = img.bits();
    int srcSize = img.depth() >> 3; // This is the part that is incompatible with lower than 8-bit..
    int iw = img.width();
    int ih = img.height();

    if (!sr.isEmpty()) {
        iw = sr.width();
        ih = sr.height();
        // Adjust the image according to the source offset...
        srcBits += ((sr.y() * srcBPL) + sr.x() * srcSize);
    }

    // adapt the x parameters
    int x = qRound(pt.x());
    int cx1 = clip.x();
    int cx2 = clip.x() + clip.width();
    if (x < cx1) {
        int d = cx1 - x;
        srcBits += srcSize * d;
        iw -= d;
        x = cx1;
    }
    if (x + iw > cx2) {
        int d = x + iw - cx2;
        iw -= d;
    }
    if (iw <= 0)
        return;

    // adapt the y paremeters...
    int cy1 = clip.y();
    int cy2 = clip.y() + clip.height();
    int y = qRound(pt.y());
    if (y < cy1) {
        int d = cy1 - y;
        srcBits += srcBPL * d;
        ih -= d;
        y = cy1;
    }
    if (y + ih > cy2) {
        int d = y + ih - cy2;
        ih -= d;
    }
    if (ih <= 0)
        return;

    // call the blend function...
    int dstSize = rasterBuffer->bytesPerPixel();
    qsizetype dstBPL = rasterBuffer->bytesPerLine();
    auto *dst = rasterBuffer->buffer() + x * dstSize + y * dstBPL;
    if (dstSize == 4 && srcSize == 4 && qint64(iw) * ih >= (img.hasAlphaChannel() ? 192 : 512) * 1024 && ih >= 64
        && separateBuffers(rasterBuffer.data(), img.constBits(), srcBPL, img.height())) {
#if defined(Q_OS_MACOS) && defined(Q_PROCESSOR_ARM_64)
        // Large premultiplied blits saturate memory bandwidth with two threads.
        const int limit = img.format() == QImage::Format_ARGB32_Premultiplied
                && rasterBuffer->format == QImage::Format_ARGB32_Premultiplied
                && qint64(iw) * ih >= 4096 * 1024 ? 1 : 3;
#else
        constexpr int limit = 3;
#endif
        rasterRows(ih, [=](int row, int n) {
            func(dst + row * dstBPL, dstBPL, srcBits + row * srcBPL, srcBPL, iw, n, alpha);
        }, limit);
    } else {
        func(dst, dstBPL, srcBits, srcBPL, iw, ih, alpha);
    }
}

void QRasterPaintEnginePrivate::blitImage(const QPointF &pt,
                                          const QImage &img,
                                          const QRect &clip,
                                          const QRect &sr)
{
    if (!clip.isValid())
        return;
    if (pt.x() > qreal(clip.right()) || pt.y() > qreal(clip.bottom()))
        return;
    if ((pt.x() + img.width()) < qreal(clip.left()) || (pt.y() + img.height()) < qreal(clip.top()))
        return;

    Q_ASSERT(img.depth() >= 8);

    qsizetype srcBPL = img.bytesPerLine();
    const uchar *srcBits = img.bits();
    int srcSize = img.depth() >> 3; // This is the part that is incompatible with lower than 8-bit..
    int iw = img.width();
    int ih = img.height();

    if (!sr.isEmpty()) {
        iw = sr.width();
        ih = sr.height();
        // Adjust the image according to the source offset...
        srcBits += ((sr.y() * srcBPL) + sr.x() * srcSize);
    }

    // adapt the x parameters
    int x = qRound(pt.x());
    int cx1 = clip.x();
    int cx2 = clip.x() + clip.width();
    if (x < cx1) {
        int d = cx1 - x;
        srcBits += srcSize * d;
        iw -= d;
        x = cx1;
    }
    if (x + iw > cx2) {
        int d = x + iw - cx2;
        iw -= d;
    }
    if (iw <= 0)
        return;

    // adapt the y paremeters...
    int cy1 = clip.y();
    int cy2 = clip.y() + clip.height();
    int y = qRound(pt.y());
    if (y < cy1) {
        int d = cy1 - y;
        srcBits += srcBPL * d;
        ih -= d;
        y = cy1;
    }
    if (y + ih > cy2) {
        int d = y + ih - cy2;
        ih -= d;
    }
    if (ih <= 0)
        return;

    // blit..
    int dstSize = rasterBuffer->bytesPerPixel();
    qsizetype dstBPL = rasterBuffer->bytesPerLine();
    uchar *dst = rasterBuffer->buffer() + x * dstSize + y * dstBPL;

    const int len = iw * (qt_depthForFormat(rasterBuffer->format) >> 3);
#if defined(Q_OS_MACOS) && defined(Q_PROCESSOR_ARM_64)
    // Contiguous copies avoid waking the raster workers on Apple Silicon.
    if (dstBPL == len && srcBPL == len
            && separateBuffers(rasterBuffer.data(), img.constBits(), srcBPL, img.height())) {
        // After a clear the last rows are more likely to remain in cache.
        // Copy at most the last 8 MiB in reverse block order, keeping
        // memcpy sequential inside each block and for the remaining prefix.
        constexpr size_t block = 1024 * 1024;
        size_t remaining = size_t(len) * ih;
        if (remaining >= 4 * block) {
            for (int i = 0; i < 8 && remaining > block; ++i) {
                remaining -= block;
                memcpy(dst + remaining, srcBits + remaining, block);
            }
        }
        memcpy(dst, srcBits, remaining);
        return;
    }
#endif
    const auto copy = [=](int first, int rows) {
        for (int i = first; i < first + rows; ++i)
            memcpy(dst + i * dstBPL, srcBits + i * srcBPL, len);
    };
    if (qint64(iw) * ih >= 512 * 1024 && ih >= 64 && dstSize == 4
        && separateBuffers(rasterBuffer.data(), img.constBits(), srcBPL, img.height()))
        rasterRows(ih, copy);
    else
        copy(0, ih);
}


void QRasterPaintEnginePrivate::systemStateChanged()
{
    deviceRectUnclipped = QRect(0, 0,
            qMin(QT_RASTER_COORD_LIMIT, device->width()),
            qMin(QT_RASTER_COORD_LIMIT, device->height()));

    if (!systemClip.isEmpty()) {
        QRegion clippedDeviceRgn = systemClip & deviceRectUnclipped;
        deviceRect = clippedDeviceRgn.boundingRect();
        baseClip->setClipRegion(clippedDeviceRgn);
    } else {
        deviceRect = deviceRectUnclipped;
        baseClip->setClipRect(deviceRect);
    }
#ifdef QT_DEBUG_DRAW
    qDebug() << "systemStateChanged" << this << "deviceRect" << deviceRect << deviceRectUnclipped << systemClip;
#endif

    exDeviceRect = deviceRect;

    Q_Q(QRasterPaintEngine);
    if (q->state()) {
        q->state()->strokeFlags |= QPaintEngine::DirtyClipRegion;
        q->state()->fillFlags |= QPaintEngine::DirtyClipRegion;
        q->state()->pixmapFlags |= QPaintEngine::DirtyClipRegion;
    }
}

void QRasterPaintEnginePrivate::updateMatrixData(QSpanData *spanData, const QBrush &b, const QTransform &m)
{
    if (b.d->style == Qt::NoBrush || b.d->style == Qt::SolidPattern)
        return;

    Q_Q(QRasterPaintEngine);
    bool bilinear = q->state()->flags.bilinear;

    if (b.d->transform.type() > QTransform::TxNone) { // FALCON: optimize
        spanData->setupMatrix(b.transform() * m, bilinear);
    } else {
        if (m.type() <= QTransform::TxTranslate) {
            // specialize setupMatrix for translation matrices
            // to avoid needless matrix inversion
            spanData->m11 = 1;
            spanData->m12 = 0;
            spanData->m13 = 0;
            spanData->m21 = 0;
            spanData->m22 = 1;
            spanData->m23 = 0;
            spanData->m33 = 1;
            spanData->dx = -m.dx();
            spanData->dy = -m.dy();
            spanData->txop = m.type();
            spanData->bilinear = bilinear;
            spanData->fast_matrix = qAbs(m.dx()) < 1e4 && qAbs(m.dy()) < 1e4;
            spanData->adjustSpanMethods();
        } else {
            spanData->setupMatrix(m, bilinear);
        }
    }
}

// #define QT_CLIPPING_RATIOS

#ifdef QT_CLIPPING_RATIOS
int rectClips;
int regionClips;
int totalClips;

static void checkClipRatios(QRasterPaintEnginePrivate *d)
{
    if (d->clip()->hasRectClip)
        rectClips++;
    if (d->clip()->hasRegionClip)
        regionClips++;
    totalClips++;

    if ((totalClips % 5000) == 0) {
        printf("Clipping ratio: rectangular=%f%%, region=%f%%, complex=%f%%\n",
               rectClips * 100.0 / (qreal) totalClips,
               regionClips * 100.0 / (qreal) totalClips,
               (totalClips - rectClips - regionClips) * 100.0 / (qreal) totalClips);
        totalClips = 0;
        rectClips = 0;
        regionClips = 0;
    }

}
#endif

static void qrasterpaintengine_state_setNoClip(QRasterPaintEngineState *s)
{
    if (s->flags.has_clip_ownership)
        delete s->clip;
    s->clip = nullptr;
    s->flags.has_clip_ownership = false;
}

static void qrasterpaintengine_dirty_clip(QRasterPaintEnginePrivate *d, QRasterPaintEngineState *s)
{
    s->fillFlags |= QPaintEngine::DirtyClipPath;
    s->strokeFlags |= QPaintEngine::DirtyClipPath;
    s->pixmapFlags |= QPaintEngine::DirtyClipPath;

    d->solid_color_filler.clip = d->clip();
    d->solid_color_filler.adjustSpanMethods();

#ifdef QT_DEBUG_DRAW
    dumpClip(d->rasterBuffer->width(), d->rasterBuffer->height(), &*d->clip());
#endif

}


/*!
    \internal
*/
void QRasterPaintEngine::clip(const QVectorPath &path, Qt::ClipOperation op)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::clip(): " << path << op;

    if (path.elements()) {
        for (int i=0; i<path.elementCount(); ++i) {
            qDebug() << " - " << path.elements()[i]
                     << '(' << path.points()[i*2] << ", " << path.points()[i*2+1] << ')';
        }
    } else {
        for (int i=0; i<path.elementCount(); ++i) {
            qDebug() << " ---- "
                     << '(' << path.points()[i*2] << ", " << path.points()[i*2+1] << ')';
        }
    }
#endif

    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    // There are some cases that are not supported by clip(QRect)
    if (op != Qt::IntersectClip || !s->clip || s->clip->hasRectClip || s->clip->hasRegionClip) {
        if (s->matrix.type() <= QTransform::TxScale
            && path.isRect()) {
#ifdef QT_DEBUG_DRAW
            qDebug(" --- optimizing vector clip to rect clip...");
#endif
            const qreal *points = path.points();
            QRectF r(points[0], points[1], points[4]-points[0], points[5]-points[1]);
            if (setClipRectInDeviceCoords(s->matrix.mapRect(r).toAlignedRect(), op))
                return;
        }
    }

    if (op == Qt::NoClip) {
        qrasterpaintengine_state_setNoClip(s);

    } else {
        QClipData *base = d->baseClip.data();

        // Intersect with current clip when available...
        if (op == Qt::IntersectClip && s->clip)
            base = s->clip;

        // We always intersect, except when there is nothing to
        // intersect with, in which case we simplify the operation to
        // a replace...
        Qt::ClipOperation isectOp = Qt::IntersectClip;
        if (base == nullptr)
            isectOp = Qt::ReplaceClip;

        QClipData *newClip = new QClipData(d->rasterBuffer->height());
        newClip->initialize();
        ClipData clipData = { base, newClip, isectOp };
        ensureOutlineMapper();
        rasterizeShape(d, path, qt_span_clip, &clipData, s);

        newClip->fixup();

        if (s->flags.has_clip_ownership)
            delete s->clip;

        s->clip = newClip;
        s->flags.has_clip_ownership = true;
    }
    qrasterpaintengine_dirty_clip(d, s);
}



/*!
    \internal
*/
void QRasterPaintEngine::clip(const QRect &rect, Qt::ClipOperation op)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::clip(): " << rect << op;
#endif

    QRasterPaintEngineState *s = state();

    if (op == Qt::NoClip) {
        qrasterpaintengine_state_setNoClip(s);

    } else if (s->matrix.type() > QTransform::TxScale) {
        QPaintEngineEx::clip(rect, op);
        return;

    } else if (!setClipRectInDeviceCoords(s->matrix.mapRect(QRectF(rect)).toRect(), op)) {
        QPaintEngineEx::clip(rect, op);
        return;
    }
}


bool QRasterPaintEngine::setClipRectInDeviceCoords(const QRect &r, Qt::ClipOperation op)
{
    Q_D(QRasterPaintEngine);
    // normalize before using the & operator which uses QRect::normalize()
    // internally which will give us the wrong values.
    QRect clipRect = qrect_normalized(r) & d->deviceRect;
    QRasterPaintEngineState *s = state();

    if (op == Qt::ReplaceClip || s->clip == nullptr) {

        // No current clip, hence we intersect with sysclip and be
        // done with it...
        QRegion clipRegion = systemClip();
        QClipData *clip = new QClipData(d->rasterBuffer->height());

        if (clipRegion.isEmpty())
            clip->setClipRect(clipRect);
        else
            clip->setClipRegion(clipRegion & clipRect);

        if (s->flags.has_clip_ownership)
            delete s->clip;

        s->clip = clip;
        s->clip->enabled = true;
        s->flags.has_clip_ownership = true;

    } else if (op == Qt::IntersectClip){ // intersect clip with current clip
        QClipData *base = s->clip;

        Q_ASSERT(base);
        if (base->hasRectClip || base->hasRegionClip) {
            if (!s->flags.has_clip_ownership) {
                s->clip = new QClipData(d->rasterBuffer->height());
                s->flags.has_clip_ownership = true;
            }
            if (base->hasRectClip)
                s->clip->setClipRect(base->clipRect & clipRect);
            else
                s->clip->setClipRegion(base->clipRegion & clipRect);
            s->clip->enabled = true;
        } else {
            return false;
        }
    } else {
        return false;
    }

    qrasterpaintengine_dirty_clip(d, s);
    return true;
}


/*!
    \internal
*/
void QRasterPaintEngine::clip(const QRegion &region, Qt::ClipOperation op)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::clip(): " << region << op;
#endif

    Q_D(QRasterPaintEngine);

    if (region.rectCount() == 1) {
        clip(region.boundingRect(), op);
        return;
    }

    QRasterPaintEngineState *s = state();
    const QClipData *clip = d->clip();
    const QClipData *baseClip = d->baseClip.data();

    if (op == Qt::NoClip) {
        qrasterpaintengine_state_setNoClip(s);
    } else if (s->matrix.type() > QTransform::TxScale
               || (op == Qt::IntersectClip && !clip->hasRectClip && !clip->hasRegionClip)
               || (op == Qt::ReplaceClip && !baseClip->hasRectClip && !baseClip->hasRegionClip)) {
        QPaintEngineEx::clip(region, op);
    } else {
        const QClipData *curClip;
        QClipData *newClip;

        if (op == Qt::IntersectClip)
            curClip = clip;
        else
            curClip = baseClip;

        if (s->flags.has_clip_ownership) {
            newClip = s->clip;
            Q_ASSERT(newClip);
        } else {
            newClip = new QClipData(d->rasterBuffer->height());
            s->clip = newClip;
            s->flags.has_clip_ownership = true;
        }

        QRegion r = s->matrix.map(region);
        if (curClip->hasRectClip)
            newClip->setClipRegion(r & curClip->clipRect);
        else if (curClip->hasRegionClip)
            newClip->setClipRegion(r & curClip->clipRegion);

        qrasterpaintengine_dirty_clip(d, s);
    }
}

/*!
 \fn const QClipData *QRasterPaintEngine::clipData() const

 \internal
*/


/*!
    \internal
*/
void QRasterPaintEngine::fillPath(const QPainterPath &path, QSpanData *fillData)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " --- fillPath, bounds=" << path.boundingRect();
#endif

    if (!fillData->blend)
        return;

    Q_D(QRasterPaintEngine);

    const QRectF controlPointRect = path.controlPointRect();

    QRasterPaintEngineState *s = state();
    const QRect deviceRect = s->matrix.mapRect(controlPointRect).toRect();
    ProcessSpans blend = d->getBrushFunc(deviceRect, fillData);
    const bool do_clip = (deviceRect.left() < -QT_RASTER_COORD_LIMIT
                          || deviceRect.right() > QT_RASTER_COORD_LIMIT
                          || deviceRect.top() < -QT_RASTER_COORD_LIMIT
                          || deviceRect.bottom() > QT_RASTER_COORD_LIMIT);

    if (!s->flags.antialiased && !do_clip) {
        d->initializeRasterizer(fillData);
        d->rasterizer->rasterize(path * s->matrix, path.fillRule());
        return;
    }

    ensureOutlineMapper();
    d->rasterize(d->outlineMapper->convertPath(path), blend, fillData, d->rasterBuffer.data());
}

#if defined(QT_COMPILER_SUPPORTS_AVX2)
extern void qt_solidRectRows_avx2(uchar *, int, int, int, uint, int, int);
#endif

static inline void fillOpaqueRows(QRasterBuffer *rb, int x, int y, int width, int height, uint color)
{
#if defined(QT_COMPILER_SUPPORTS_AVX2)
    if (width >= 48 && qCpuHasFeature(ArchHaswell)) {
        // After a surface clear the last scanlines are more likely to still be hot.
        const bool reverse = width >= 256 && height >= 128;
        qt_solidRectRows_avx2(rb->scanLine(reverse ? y + height - 1 : y) + x * 4,
                              reverse ? -rb->bytesPerLine() : rb->bytesPerLine(),
                              width, height, color, 0, 0);
        return;
    }
#endif
#if defined(Q_OS_MACOS) && defined(Q_PROCESSOR_ARM_64)
    if (width >= 256) {
        // Keep the colour in one register across rows. Consecutive paired stores
        // avoid interleaving equal lanes and amortize loop overhead on wide spans.
        const auto pixels = vdupq_n_u32(color);
        for (int row = y; row < y + height; ++row) {
            auto *dst = reinterpret_cast<uint *>(rb->scanLine(row)) + x;
            int i = 0;
            for (; i <= width - 64; i += 64) {
                for (int j = 0; j < 64; j += 4)
                    vst1q_u32(dst + i + j, pixels);
            }
            for (; i <= width - 4; i += 4)
                vst1q_u32(dst + i, pixels);
            if (i < width)
                vst1q_u32(dst + width - 4, pixels);
        }
        return;
    }
#endif
    for (int row = y; row < y + height; ++row)
        fillRun(reinterpret_cast<uint *>(rb->scanLine(row)) + x, color, width);
}

static void fillRect_normalized(const QRect &r, QSpanData *data,
                                QRasterPaintEnginePrivate *pe)
{
    int x1, x2, y1, y2;

    bool rectClipped = true;

    if (data->clip) {
        x1 = qMax(r.x(), data->clip->xmin);
        x2 = qMin(r.x() + r.width(), data->clip->xmax);
        y1 = qMax(r.y(), data->clip->ymin);
        y2 = qMin(r.y() + r.height(), data->clip->ymax);
        rectClipped = data->clip->hasRectClip;

    } else if (pe) {
        x1 = qMax(r.x(), pe->deviceRect.x());
        x2 = qMin(r.x() + r.width(), pe->deviceRect.x() + pe->deviceRect.width());
        y1 = qMax(r.y(), pe->deviceRect.y());
        y2 = qMin(r.y() + r.height(), pe->deviceRect.y() + pe->deviceRect.height());
    } else {
        x1 = qMax(r.x(), 0);
        x2 = qMin(r.x() + r.width(), data->rasterBuffer->width());
        y1 = qMax(r.y(), 0);
        y2 = qMin(r.y() + r.height(), data->rasterBuffer->height());
    }

    if (x2 <= x1 || y2 <= y1)
        return;

    const int width = x2 - x1;
    const int height = y2 - y1;

    // A region already stores disjoint rectangles. For a solid overwrite
    // there is no need to expand it into one clip span per scanline.
    if (!rectClipped && data->clip->hasRegionClip && data->fillRect && pe
        && data->type == QSpanData::Solid
        && (data->rasterBuffer->compositionMode == QPainter::CompositionMode_Source
            || (data->rasterBuffer->compositionMode == QPainter::CompositionMode_SourceOver
                && data->solidColor.isOpaque()))) {
        auto *rb = data->rasterBuffer;
        const bool direct = rb->format == QImage::Format_ARGB32_Premultiplied
                         || (rb->format == QImage::Format_RGB32 && data->solidColor.isOpaque());
        const uint color = data->solidColor.toArgb32();
        const QRect bounds(x1, y1, width, height);
        const QRegion &region = data->clip->clipRegion;
        if (direct && region.rectCount() >= 4 && bounds.contains(region.boundingRect())) {
            // A region consists of disjoint horizontal bands. Visit narrow
            // rectangles in scanline order to avoid cycling between rows
            // at equal cache offsets on every new column.
            for (auto it = region.begin(); it != region.end();) {
                auto first = it++;
                while (it != region.end() && it->top() == first->top() && it->bottom() == first->bottom())
                    ++it;
                if (it - first < 4) {
                    for (auto tile = first; tile != it; ++tile)
                        fillOpaqueRows(rb, tile->x(), tile->y(), tile->width(), tile->height(), color);
                } else {
                    for (int y = first->top(); y <= first->bottom(); ++y) {
                        auto *dst = reinterpret_cast<uint *>(rb->scanLine(y));
                        for (auto tile = first; tile != it; ++tile)
                            fillRun(dst + tile->x(), color, tile->width());
                    }
                }
            }
            return;
        }
        for (const QRect &part : region) {
            const QRect tile = part.intersected(bounds);
            if (tile.isEmpty())
                continue;
            if (direct && tile.width() <= 128)
                fillOpaqueRows(rb, tile.x(), tile.y(), tile.width(), tile.height(), color);
            else
                data->fillRect(rb, tile.x(), tile.y(), tile.width(), tile.height(), data->solidColor);
        }
        return;
    }

    bool isUnclipped = rectClipped
                       || (pe && pe->isUnclipped_normalized(QRect(x1, y1, width, height)));

    if (pe && isUnclipped) {
        const QPainter::CompositionMode mode = pe->rasterBuffer->compositionMode;

        if (data->fillRect && (mode == QPainter::CompositionMode_Source
                               || (mode == QPainter::CompositionMode_SourceOver
                                   && data->solidColor.isOpaque())))
        {
#if defined(Q_OS_MACOS) && defined(Q_PROCESSOR_ARM_64)
            constexpr int parallelThreshold = 4096 * 1024;
            // A contiguous surface goes through a single streaming qt_memfill.
            // Splitting it across threads adds CPU cost without improving throughput.
            constexpr int fillWorkers = 1;
            const bool contiguous = data->rasterBuffer->bytesPerLine() == qsizetype(width) * 4;
            const qint64 pixels = qint64(width) * height;
            const bool parallelFill = !contiguous && pixels >= parallelThreshold;
            if (width >= 256 && pixels < parallelThreshold
                    && data->rasterBuffer->format == QImage::Format_ARGB32_Premultiplied) {
                // After a clear, the last rows are more likely to remain in cache.
                // Use paired stores there and stream the rest with qt_memfill32.
                constexpr int cachePixels = 8 * 1024 * 1024 / sizeof(uint);
                const int rows = pixels <= cachePixels ? height : cachePixels / (2 * width);
                fillOpaqueRows(data->rasterBuffer, x1, y1 + height - rows, width, rows,
                               data->solidColor.toArgb32());
                if (rows < height)
                    data->fillRect(data->rasterBuffer, x1, y1, width, height - rows, data->solidColor);
                return;
            }
#else
            constexpr int parallelThreshold = 1024 * 1024;
            constexpr int fillWorkers = 3;
            const bool parallelFill = qint64(width) * height >= parallelThreshold;
#endif
            if (parallelFill && height >= 64
                && data->rasterBuffer->format == QImage::Format_ARGB32_Premultiplied) {
                rasterRows(height, [=](int row, int n) {
                    data->fillRect(data->rasterBuffer, x1, y1 + row, width, n, data->solidColor);
                }, fillWorkers);
            } else {
                data->fillRect(data->rasterBuffer, x1, y1, width, height, data->solidColor);
            }
            return;
        }
    }

    ProcessSpans blend = isUnclipped ? data->unclipped_blend : data->blend;

    const auto render = [=](int first, int rows) {
        const int nspans = 256;
        QT_FT_Span spans[nspans];

        Q_ASSERT(data->blend);
        int y = y1 + first;
        const int bottom = y + rows;
        while (y < bottom) {
            int n = qMin(nspans, bottom - y);
            int i = 0;
            while (i < n) {
                spans[i].x = x1;
                spans[i].len = width;
                spans[i].y = y + i;
                spans[i].coverage = 255;
                ++i;
            }

            blend(n, spans, data);
            y += n;
        }
    };
    if (isUnclipped && data->type == QSpanData::Solid && qint64(width) * height >= 512 * 1024
        && height >= 64 && data->rasterBuffer->format == QImage::Format_ARGB32_Premultiplied)
        rasterRows(height, render);
    else
        render(0, height);
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawRects(const QRect *rects, int rectCount)
{
#ifdef QT_DEBUG_DRAW
    qDebug(" - QRasterPaintEngine::drawRect(), rectCount=%d", rectCount);
#endif
    Q_D(QRasterPaintEngine);
    ensureRasterState();
    QRasterPaintEngineState *s = state();

    // Fill
    ensureBrush();
    if (s->brushData.blend) {
        if (!s->flags.antialiased && s->matrix.type() <= QTransform::TxTranslate) {
            const QRect *r = rects;
            const QRect *lastRect = rects + rectCount;

            int offset_x = int(s->matrix.dx());
            int offset_y = int(s->matrix.dy());
            while (r < lastRect) {
                QRect rect = qrect_normalized(*r);
                QRect rr = rect.translated(offset_x, offset_y);
                fillRect_normalized(rr, &s->brushData, d);
                ++r;
            }
        } else {
            QRectVectorPath path;
            for (int i=0; i<rectCount; ++i) {
                path.set(rects[i]);
                fill(path, s->brush);
            }
        }
    }

    ensurePen();
    if (s->penData.blend) {
        QRectVectorPath path;
        if (s->flags.fast_pen) {
            QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
            stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
            for (int i = 0; i < rectCount; ++i) {
                path.set(rects[i]);
                stroker.drawPath(path);
            }
        } else {
            for (int i = 0; i < rectCount; ++i) {
                path.set(rects[i]);
                stroke(path, s->pen);
            }
        }
    }
}

extern CompositionFunctionSolid qt_functionForModeSolid_C[];
// A filled axis-aligned rectangle has just four fractional edges. Keep
// the interior on the native fill path and blend each corner only once.
static bool fillSolidRect(const QRectF &rect, const QRasterPaintEngineState *s,
                          QRasterPaintEnginePrivate *d)
{
    const auto *clip = d->clip();
    if (s->matrix.type() > QTransform::TxScale
        || (s->matrix.type() == QTransform::TxScale
            && (s->flags.antialiased || s->matrix.m11() != s->matrix.m22() || s->matrix.m11() <= 0))
        || s->brush.style() != Qt::SolidPattern
        || s->intOpacity != 256 || s->brush.color().alphaF() != 1 || s->flags.legacy_rounding
        || (s->composition_mode != QPainter::CompositionMode_SourceOver
            && s->composition_mode != QPainter::CompositionMode_Source)
        || (clip && !clip->hasRectClip))
        return false;
    auto *rb = d->rasterBuffer.data();
    if (rb->format != QImage::Format_ARGB32_Premultiplied && rb->format != QImage::Format_RGB32)
        return false;
    const QRect bounds = clip ? clip->clipRect : d->deviceRect;
    const QRectF area = s->matrix.mapRect(rect).intersected(QRectF(bounds));
    if (area.isEmpty())
        return true;
    const uint color = s->brush.color().rgba();
    if (!s->flags.antialiased) {
        const int x = qRound(area.left()), y = qRound(area.top());
        const int width = qRound(area.right()) - x;
        const int bottom = qRound(area.bottom());
        if (width > 0 && bottom > y)
            fillOpaqueRows(rb, x, y, width, bottom - y, color);
        return true;
    }
    const int left = qCeil(area.left()), right = qFloor(area.right());
    const int top = qCeil(area.top()), bottom = qFloor(area.bottom());
    if (right <= left || bottom <= top)
        return false;
    const int l = qRound((left - area.left()) * 255);
    const int r = qRound((area.right() - right) * 255);
    const auto edge = [=](uint &dst, int weight) {
        dst = BYTE_MUL(color, weight) + BYTE_MUL(dst, 255 - weight);
    };
#if defined(QT_COMPILER_SUPPORTS_AVX2)
    if (right - left >= 8 && qCpuHasFeature(ArchHaswell)) {
        qt_solidRectRows_avx2(rb->scanLine(top) + left * 4, rb->bytesPerLine(),
                              right - left, bottom - top, color, l, r);
    } else
#endif
    {
        const uint leftInk = BYTE_MUL(color, l), rightInk = BYTE_MUL(color, r);
        for (int y = top; y < bottom; ++y) {
            uint *line = reinterpret_cast<uint *>(rb->scanLine(y));
            if (l)
                line[left - 1] = leftInk + BYTE_MUL(line[left - 1], 255 - l);
            fillRun(line + left, color, right - left);
            if (r)
                line[right] = rightInk + BYTE_MUL(line[right], 255 - r);
        }
    }
    const auto horizontal = [&](int y, int weight) {
        if (!weight)
            return;
        uint *line = reinterpret_cast<uint *>(rb->scanLine(y));
        if (l)
            edge(line[left - 1], qt_div_255(l * weight));
        qt_functionForModeSolid_C[QPainter::CompositionMode_Source](line + left, right - left, color, weight);
        if (r)
            edge(line[right], qt_div_255(r * weight));
    };
    horizontal(top - 1, qRound((top - area.top()) * 255));
    horizontal(bottom, qRound((area.bottom() - bottom) * 255));
    return true;
}

// A thin, axis-aligned round-join frame has four straight strips and
// four small corners. Blend the difference of the outer and inner boxes
// once per pixel, including where the two strips meet.
static bool drawRoundFrame(const QRectF &rect, QRasterPaintEngineState *s, QRasterPaintEnginePrivate *d)
{
    const QPen &pen = s->lastPen;
    const auto *clip = s->penData.clip;
    auto *rb = d->rasterBuffer.data();
    if (!s->flags.antialiased || s->flags.legacy_rounding || s->matrix.type() > QTransform::TxScale
        || s->matrix.m11() != s->matrix.m22() || pen.isCosmetic()
        || pen.style() != Qt::SolidLine || pen.joinStyle() != Qt::RoundJoin
        || s->penData.type != QSpanData::Solid || !s->penData.solidColor.isOpaque()
        || s->composition_mode != QPainter::CompositionMode_SourceOver
        || (clip && !clip->hasRectClip)
        || (rb->format != QImage::Format_ARGB32_Premultiplied && rb->format != QImage::Format_RGB32))
        return false;

    const qreal width = pen.widthF() * s->matrix.m11();
    if (!(width > 1 && width <= 2 && rect.isValid()))
        return false;
    const qreal radius = width * qreal(0.5);
    const QRectF box = s->matrix.mapRect(rect);
    const QRect bounds = clip ? clip->clipRect : d->deviceRect;
    if (!(box.width() >= 4 && box.height() >= 4
          && box.left() >= bounds.left() - 1 && box.right() <= bounds.right() + 2
          && box.top() >= bounds.top() - 1 && box.bottom() <= bounds.bottom() + 2))
        return false;

    // Match analytic AA's quarter-pixel Y grid only when both sides
    // move together. Never quantize the stroke width.
    const auto alignY = [=](qreal y) {
        if (width * 4 != qFloor(width * 4))
            return y;
        return qFloor((y - radius) * 4 + qreal(0.5)) * qreal(0.25) + radius;
    };
    const qreal l = box.left(), r = box.right(), t = alignY(box.top()), b = alignY(box.bottom());
    const int x0 = qMax(bounds.left(), qFloor(l - radius));
    const int x1 = qCeil(l + radius), x2 = qFloor(r - radius);
    const int x3 = qMin(bounds.right() + 1, qCeil(r + radius));
    const int y0 = qMax(bounds.top(), qFloor(t - radius));
    const int y1 = qCeil(t + radius), y2 = qFloor(b - radius);
    const int y3 = qMin(bounds.bottom() + 1, qCeil(b + radius));
    if (x0 > x1 || x2 > x3 || y0 > y1 || y2 > y3)
        return false;

    const uint ink = s->penData.solidColor.toArgb32();
    const auto unit = [](qreal v) { return qBound(qreal(0), v, qreal(1)); };
    const auto weight = [&](qreal v) { return qRound(unit(v) * 255); };
    const auto column = [&](int x, qreal dx) {
        const int a = weight(unit(dx + radius) - unit(dx - radius));
        const uint src = BYTE_MUL(ink, a);
        for (int y = y1; y < y2; ++y) {
            uint &dst = reinterpret_cast<uint *>(rb->scanLine(y))[x];
            dst = src + BYTE_MUL(dst, 255 - a);
        }
    };
    for (int x = x0; x < x1; ++x)
        column(x, x + 1 - l);
    for (int x = x2; x < x3; ++x)
        column(x, r - x);
    const auto row = [&](int y, qreal dy) {
        uint *line = reinterpret_cast<uint *>(rb->scanLine(y));
        const qreal outer = unit(dy + radius), inner = unit(dy - radius);
        if (x2 > x1)
            qt_functionForModeSolid_C[QPainter::CompositionMode_Source](line + x1, x2 - x1,
                                                                        ink, weight(outer - inner));
        const auto corner = [&](int x, qreal dx) {
            qreal area = unit(dx + radius) * outer - unit(dx - radius) * inner;
            // Integrate the circular cutout only in the outer quadrant,
            // which is at most one pixel wide and high.
            const qreal start = qMax(qreal(0), -dx);
            const qreal end = qMin(radius, 1 - dx);
            if (start < end && dy < 1) {
                const qreal step = (end - start) / 4;
                for (int i = 0; i < 4; ++i) {
                    const qreal u = start + (i + qreal(0.5)) * step;
                    area -= step * (outer - unit(dy + qSqrt(qMax(qreal(0), radius * radius - u * u))));
                }
            }
            const int a = weight(area);
            line[x] = INTERPOLATE_PIXEL_255(ink, a, line[x], 255 - a);
        };
        for (int x = x0; x < x1; ++x)
            corner(x, x + 1 - l);
        for (int x = x2; x < x3; ++x)
            corner(x, r - x);
    };
    for (int y = y0; y < y1; ++y)
        row(y, y + 1 - t);
    for (int y = y2; y < y3; ++y)
        row(y, b - y);
    return true;
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawRects(const QRectF *rects, int rectCount)
{
#ifdef QT_DEBUG_DRAW
    qDebug(" - QRasterPaintEngine::drawRect(QRectF*), rectCount=%d", rectCount);
#endif
#ifdef QT_FAST_SPANS
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
    if (s->pen.style() == Qt::NoPen) {
        // Preserve draw order if a subpixel rectangle needs the rasterizer.
        while (rectCount > 0 && fillSolidRect(rects->normalized(), s, d)) {
            ++rects;
            --rectCount;
        }
        if (!rectCount)
            return;
    }
    ensureRasterState();
    if (s->flags.tx_noshear) {
        ensureBrush();
        if (s->brushData.blend) {
            d->initializeRasterizer(&s->brushData);
            for (int i = 0; i < rectCount; ++i) {
                const QRectF &rect = rects[i].normalized();
                if (rect.isEmpty())
                    continue;
                const QPointF a = s->matrix.map((rect.topLeft() + rect.bottomLeft()) * 0.5f);
                const QPointF b = s->matrix.map((rect.topRight() + rect.bottomRight()) * 0.5f);
                d->rasterizer->rasterizeLine(a, b, rect.height() / rect.width());
            }
        }

        ensurePen();
        if (s->penData.blend) {
            QRectVectorPath path;
            if (s->flags.fast_pen) {
                QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
                stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
                for (int i = 0; i < rectCount; ++i) {
                    path.set(rects[i]);
                    stroker.drawPath(path);
                }
            } else {
                for (int i = 0; i < rectCount; ++i) {
                    if (!s->brushData.blend && drawRoundFrame(rects[i], s, d))
                        continue;
                    path.set(rects[i]);
                    QPaintEngineEx::stroke(path, s->lastPen);
                }
            }
        }

        return;
    }
#endif // QT_FAST_SPANS
    QPaintEngineEx::drawRects(rects, rectCount);
}


// A Bezier stays inside its control hull. Only discard segments with all
// controls beyond a common clip edge. Keep intermediate joins in one outline.
static bool trimStroke(const QVectorPath &path, const QRectF &bounds,
                       QVarLengthArray<qreal> &points,
                       QVarLengthArray<QPainterPath::ElementType> &commands)
{
    const int end = path.elementCount() - 1;
    const auto *types = path.elements();
    const auto *p = path.points();
    if (!types || types[0] != QPainterPath::MoveToElement)
        return false;
    const auto outside = [&](int i) {
        const qreal x = p[2 * i], y = p[2 * i + 1];
        return (x < bounds.left()) | ((x > bounds.right()) << 1)
             | ((y < bounds.top()) << 2) | ((y > bounds.bottom()) << 3);
    };
    int previous = outside(0);
    // Opening a closed outline is safe only when the seam and its
    // replacement round caps are completely outside the expanded clip.
    const bool closed = QPointF(p[0], p[1]) == QPointF(p[2 * end], p[2 * end + 1]);
    if ((closed && !previous) || (path.hasImplicitClose() && !closed))
        return false;
    int begin = -1;
    const auto append = [&](int last) {
        const int n = last - begin + 1;
        const int offset = commands.size();
        commands.append(types + begin, n);
        commands[offset] = QPainterPath::MoveToElement;
        points.append(p + 2 * begin, n * 2);
    };
    for (int i = 0; i < end;) {
        const int start = i;
        int mask = previous;
        if (types[i + 1] == QPainterPath::CurveToElement && i + 3 <= end) {
            mask &= outside(i + 1) & outside(i + 2);
            i += 3;
        } else if (types[i + 1] == QPainterPath::LineToElement) {
            ++i;
        } else {
            return false;
        }
        previous = outside(i);
        if (mask & previous) {
            if (begin >= 0) {
                append(start);
                begin = -1;
            }
        } else if (begin < 0) {
            begin = start;
        }
    }
    if (begin >= 0) {
        if (commands.size() + end - begin + 1 > end - 15)
            return false;
        append(end);
    }
    return commands.size() <= end - 15;
}

/*!
    \internal
*/
void QRasterPaintEngine::stroke(const QVectorPath &path, const QPen &pen)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen(pen);
    if (!s->penData.blend)
        return;

    // A zero-length round-capped line is a disk. The outline stroker
    // drops coincident vertices, so split only batches containing such
    // lines and composite each disk in submission order.
    if (path.shape() == QVectorPath::LinesHint && pen.capStyle() == Qt::RoundCap
            && pen.style() == Qt::SolidLine && !pen.isCosmetic()) {
        const auto *p = path.points();
        int first = 0;
        const auto strokeRange = [&](int end) {
            if (end > first) {
                const QVectorPath part(p + 2 * first, end - first,
                        path.elements() ? path.elements() + first : nullptr, QVectorPath::LinesHint);
                QPaintEngineEx::stroke(part, pen);
            }
        };
        for (int i = 0; i + 1 < path.elementCount(); i += 2) {
            const auto *l = p + i * 2;
            if (l[0] != l[2] || l[1] != l[3])
                continue;
            strokeRange(i);
            const qreal radius = pen.widthF() * 0.5;
            QPainterPath disk;
            disk.addEllipse(QPointF(l[0], l[1]), radius, radius);
            fill(qtVectorPathForPath(disk), pen.brush());
            first = i + 2;
        }
        if (first) {
            strokeRange(path.elementCount());
            return;
        }
    }

    if (s->penData.clip && s->matrix.type() <= QTransform::TxTranslate
        && pen.joinStyle() == Qt::RoundJoin && pen.capStyle() == Qt::RoundCap) {
        const qreal pad = qMax(qreal(1), pen.widthF());
        const auto rect = path.controlPointRect().translated(s->matrix.dx(), s->matrix.dy());
        const auto *clip = s->penData.clip;
        const QRectF extent(clip->xmin, clip->ymin, clip->xmax - clip->xmin, clip->ymax - clip->ymin);
        if (!rect.adjusted(-pad, -pad, pad, pad).intersects(extent))
            return;
        if (path.elementCount() >= 64 && !s->flags.fast_pen && !pen.isCosmetic()
            && pen.style() == Qt::SolidLine && !extent.contains(rect)) {
            // Leave room for offset curves, round caps and AA coverage.
            const qreal margin = 4 * pad + 2;
            const auto clipBounds = extent.translated(-s->matrix.dx(), -s->matrix.dy())
                    .adjusted(-margin, -margin, margin, margin);
            QVarLengthArray<qreal> points;
            QVarLengthArray<QPainterPath::ElementType> commands;
            if (trimStroke(path, clipBounds, points, commands)) {
                if (!commands.isEmpty()) {
                    const QVectorPath visible(points.constData(), commands.size(), commands.constData(),
                                              path.shape() | QVectorPath::ExplicitOpen);
                    QPaintEngineEx::stroke(visible, pen);
                }
                return;
            }
        }
    }

    if (s->flags.fast_pen && s->flags.antialiased && path.elementCount() >= 4
        && path.elements() && (path.hints() & QVectorPath::CurvedShapeMask)
        && pen.style() == Qt::SolidLine && !pen.isCosmetic() && pen.widthF() * s->txscale == 1) {
        // Direct AA hairlines accumulate coverage at crossings. Use them
        // for solid opaque round strokes only. Other styles need the full
        // outline to preserve their join, cap and composition semantics.
        if (pen.joinStyle() != Qt::RoundJoin || pen.capStyle() != Qt::RoundCap
            || s->penData.type != QSpanData::Solid || !s->penData.solidColor.isOpaque()
            || s->compositionMode() != QPainter::CompositionMode_SourceOver) {
            QPaintEngineEx::stroke(path, pen);
            return;
        }
    }
    if (s->flags.fast_pen) {
        QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
        stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
        stroker.drawPath(path);
    } else if (s->flags.non_complex_pen && path.shape() == QVectorPath::LinesHint) {
        qreal width = qt_pen_is_cosmetic(s->lastPen, s->renderHints)
                      ? (qpen_widthf(s->lastPen) == 0 ? 1 : qpen_widthf(s->lastPen))
                      : qpen_widthf(s->lastPen) * s->txscale;
        int dashIndex = 0;
        qreal dashOffset = s->lastPen.dashOffset();
        bool inDash = true;
        qreal patternLength = 0;
        const QVector<qreal> pattern = s->lastPen.dashPattern();
        for (int i = 0; i < pattern.size(); ++i)
            patternLength += pattern.at(i);

        if (patternLength > 0) {
            int n = qFloor(dashOffset / patternLength);
            dashOffset -= n * patternLength;
            while (dashOffset >= pattern.at(dashIndex)) {
                dashOffset -= pattern.at(dashIndex);
                if (++dashIndex >= pattern.size())
                    dashIndex = 0;
                inDash = !inDash;
            }
        }

        Q_D(QRasterPaintEngine);
        d->initializeRasterizer(&s->penData);
        int lineCount = path.elementCount() / 2;
        const QLineF *lines = reinterpret_cast<const QLineF *>(path.points());

        for (int i = 0; i < lineCount; ++i) {
            if (lines[i].p1() == lines[i].p2()) {
                if (s->lastPen.capStyle() != Qt::FlatCap) {
                    QPointF p = lines[i].p1();
                    QLineF line = s->matrix.map(QLineF(QPointF(p.x() - width*0.5, p.y()),
                                                       QPointF(p.x() + width*0.5, p.y())));
                    d->rasterizer->rasterizeLine(line.p1(), line.p2(), width / line.length());
                }
                continue;
            }

            const QLineF line = s->matrix.map(lines[i]);
            if (qpen_style(s->lastPen) == Qt::SolidLine) {
                d->rasterizer->rasterizeLine(line.p1(), line.p2(),
                                            width / line.length(),
                                            s->lastPen.capStyle() == Qt::SquareCap);
            } else {
                // LinesHint means each line is distinct, so restart dashing
                int dIndex = dashIndex;
                qreal dOffset = dashOffset;
                bool inD = inDash;
                d->rasterizeLine_dashed(line, width, &dIndex, &dOffset, &inD);
            }
        }
    }
    else
        QPaintEngineEx::stroke(path, pen);
}

QRect QRasterPaintEngine::toNormalizedFillRect(const QRectF &rect)
{
    QRasterPaintEngineState *s = state();

    qreal delta = s->flags.legacy_rounding ? aliasedCoordinateDelta : qreal(0);

    int x1 = qRound(rect.x() + delta);
    int y1 = qRound(rect.y() + delta);
    int x2 = qRound(rect.right() + delta);
    int y2 = qRound(rect.bottom() + delta);

    if (x2 < x1)
        qSwap(x1, x2);
    if (y2 < y1)
        qSwap(y1, y2);

    return QRect(x1, y1, x2 - x1, y2 - y1);
}

/*!
    \internal
*/
void QRasterPaintEngine::fill(const QVectorPath &path, const QBrush &brush)
{
    if (path.isEmpty())
        return;
#ifdef QT_DEBUG_DRAW
    QRectF rf = path.controlPointRect();
    qDebug() << "QRasterPaintEngine::fill(): "
             << "size=" << path.elementCount()
             << ", hints=" << Qt::hex << path.hints()
             << rf << brush;
#endif

    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensureBrush(brush);
    if (!s->brushData.blend)
        return;

    if (path.shape() == QVectorPath::RectangleHint) {
        if (!s->flags.antialiased && s->matrix.type() <= QTransform::TxScale) {
            const qreal *p = path.points();
            QPointF tl = QPointF(p[0], p[1]) * s->matrix;
            QPointF br = QPointF(p[4], p[5]) * s->matrix;
            fillRect_normalized(toNormalizedFillRect(QRectF(tl, br)), &s->brushData, d);
            return;
        }
        ensureRasterState();
        if (s->flags.tx_noshear) {
            d->initializeRasterizer(&s->brushData);
            // ### Is normalizing really necessary here?
            const qreal *p = path.points();
            QRectF r = QRectF(p[0], p[1], p[2] - p[0], p[7] - p[1]).normalized();
            if (!r.isEmpty()) {
                const QPointF a = s->matrix.map((r.topLeft() + r.bottomLeft()) * 0.5f);
                const QPointF b = s->matrix.map((r.topRight() + r.bottomRight()) * 0.5f);
                d->rasterizer->rasterizeLine(a, b, r.height() / r.width());
            }
            return;
        }
    }

    // ### Optimize for non transformed ellipses and rectangles...
    QRectF cpRect = path.controlPointRect();
    const QRectF pathDeviceRect = s->matrix.mapRect(cpRect);
    // Skip paths that by conservative estimates are completely outside the paint device.
    if (!pathDeviceRect.intersects(QRectF(d->deviceRect)) || !pathDeviceRect.isValid())
        return;

    const auto *clip = s->brushData.clip;
    if (clip && clip->hasRectClip && !pathDeviceRect.intersects(QRectF(clip->clipRect)))
        return;

    ProcessSpans blend = d->getBrushFunc(pathDeviceRect, &s->brushData);

        // ### Falcon
//         const bool do_clip = (deviceRect.left() < -QT_RASTER_COORD_LIMIT
//                               || deviceRect.right() > QT_RASTER_COORD_LIMIT
//                               || deviceRect.top() < -QT_RASTER_COORD_LIMIT
//                               || deviceRect.bottom() > QT_RASTER_COORD_LIMIT);

        // ### Falonc: implement....
//         if (!s->flags.antialiased && !do_clip) {
//             d->initializeRasterizer(&s->brushData);
//             d->rasterizer->rasterize(path * d->matrix, path.fillRule());
//             return;
//         }

    ensureOutlineMapper();
    rasterizeShape(d, path, blend, &s->brushData, s);
}

static inline bool isIntegralFillRect(const QRectF &r, const QRect &deviceRect)
{
    // Bound the coordinates before converting them to int. Fractional edges
    // still require coverage, even if they are very close to a pixel boundary.
    return r.isValid() && r.left() >= 0 && r.top() >= 0
            && r.right() <= deviceRect.right() + 1 && r.bottom() <= deviceRect.bottom() + 1
            && r.x() == int(r.x()) && r.y() == int(r.y())
            && r.width() == int(r.width()) && r.height() == int(r.height());
}

void QRasterPaintEngine::fillRect(const QRectF &r, QSpanData *data)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    if (s->flags.antialiased && s->matrix.type() == QTransform::TxTranslate
        && r.isValid() && data->clip && data->clip->hasRectClip && data->fillRect
        && data->type == QSpanData::Solid && data->solidColor.isOpaque()
        && (s->composition_mode == QPainter::CompositionMode_SourceOver
            || s->composition_mode == QPainter::CompositionMode_Source)) {
        const QRectF translated = r.translated(s->matrix.dx(), s->matrix.dy());
        const auto &clip = data->clip->clipRect;
        // Fractional edges outside the clip do not affect its interior.
        if (!clip.isEmpty() && translated.contains(QRectF(clip))) {
            auto *rb = data->rasterBuffer;
            if (qint64(clip.width()) * clip.height() >= 1024 * 1024) {
                fillRect_normalized(clip, data, d);
                return;
            }
            if (rb->format == QImage::Format_ARGB32_Premultiplied || rb->format == QImage::Format_RGB32) {
                fillOpaqueRows(rb, clip.x(), clip.y(), clip.width(), clip.height(),
                               data->solidColor.toArgb32());
                return;
            }
        }
        // For partial fills, test alignment after applying the translation.
        if (s->composition_mode == QPainter::CompositionMode_SourceOver
            && isIntegralFillRect(translated, d->deviceRect)) {
            fillRect_normalized(translated.toRect(), data, d);
            return;
        }
    }
    if (s->flags.antialiased && s->matrix.type() == QTransform::TxNone
            && isIntegralFillRect(r, d->deviceRect)) {
        fillRect_normalized(r.toRect(), data, d);
        return;
    }
    if (!s->flags.antialiased) {
        uint txop = s->matrix.type();
        if (txop == QTransform::TxNone) {
            fillRect_normalized(toNormalizedFillRect(r), data, d);
            return;
        } else if (txop == QTransform::TxTranslate) {
            const QRect rr = toNormalizedFillRect(r.translated(s->matrix.dx(), s->matrix.dy()));
            fillRect_normalized(rr, data, d);
            return;
        } else if (txop == QTransform::TxScale) {
            const QRect rr = toNormalizedFillRect(s->matrix.mapRect(r));
            fillRect_normalized(rr, data, d);
            return;
        }
    }
    ensureRasterState();
    if (s->flags.tx_noshear) {
        d->initializeRasterizer(data);
        QRectF nr = r.normalized();
        if (!nr.isEmpty()) {
            const QPointF a = s->matrix.map((nr.topLeft() + nr.bottomLeft()) * 0.5f);
            const QPointF b = s->matrix.map((nr.topRight() + nr.bottomRight()) * 0.5f);
            const qreal aspect = nr.height() / nr.width();
            if (s->flags.antialiased && s->matrix.type() == QTransform::TxRotate
                && data->type == QSpanData::Solid && data->unclipped_blend
                && (!d->clip() || d->clip()->hasRectClip)) {
                // Repeated rotated fills can reuse coverage with a different ink.
                // Wait for a second hit before recording a moving rectangle.
                struct RotatedFill {
                    QRect clip;
                    qreal geometry[5];
                    RasterCoverage coverage;
                };
                static thread_local RotatedFill last{};
                const QRect clip = d->clip() ? d->deviceRect.intersected(d->clip()->clipRect) : d->deviceRect;
                const qreal geometry[] = { a.x(), a.y(), b.x(), b.y(), aspect };
                if (last.clip != clip || memcmp(last.geometry, geometry, sizeof geometry)) {
                    last.clip = clip;
                    memcpy(last.geometry, geometry, sizeof geometry);
                    last.coverage.spans.clear();
                } else if (!last.coverage.spans.isEmpty()) {
                    last.coverage.replay(data->unclipped_blend, data, 0, 0);
                    return;
                } else {
                    RasterRecorder recorder{data->unclipped_blend, data, {}, false, nullptr};
                    d->rasterizer->initialize(RasterRecorder::record, &recorder);
                    d->rasterizer->rasterizeLine(a, b, aspect);
                    d->rasterizer->initialize(data->blend, data);
                    if (!recorder.overflow)
                        last.coverage.spans.swap(recorder.spans);
                    return;
                }
            }
            d->rasterizer->rasterizeLine(a, b, aspect);
        }
        return;
    }

    QPainterPath path;
    path.addRect(r);
    ensureOutlineMapper();
    fillPath(path, data);
}

/*!
    \reimp
*/
void QRasterPaintEngine::fillRect(const QRectF &r, const QBrush &brush)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::fillRecct(): " << r << brush;
#endif
    QRasterPaintEngineState *s = state();

    ensureBrush(brush);
    if (!s->brushData.blend)
        return;

    fillRect(r, &s->brushData);
}

/*!
    \reimp
*/
void QRasterPaintEngine::fillRect(const QRectF &r, const QColor &color)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << "QRasterPaintEngine::fillRect(): " << r << color;
#endif
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    d->solid_color_filler.solidColor = qPremultiply(combineAlpha256(color.rgba64(), s->intOpacity));

    if (d->solid_color_filler.solidColor.isTransparent()
        && s->composition_mode == QPainter::CompositionMode_SourceOver) {
        return;
    }
    d->solid_color_filler.clip = d->clip();
    d->solid_color_filler.adjustSpanMethods();
    fillRect(r, &d->solid_color_filler);
}

static inline bool isAbove(const QPointF *a, const QPointF *b)
{
    return a->y() < b->y();
}

static bool splitPolygon(const QPointF *points, int pointCount, QVector<QPointF> *upper, QVector<QPointF> *lower)
{
    Q_ASSERT(upper);
    Q_ASSERT(lower);

    Q_ASSERT(pointCount >= 2);

    QVector<const QPointF *> sorted;
    sorted.reserve(pointCount);

    upper->reserve(pointCount * 3 / 4);
    lower->reserve(pointCount * 3 / 4);

    for (int i = 0; i < pointCount; ++i)
        sorted << points + i;

    std::sort(sorted.begin(), sorted.end(), isAbove);

    qreal splitY = sorted.at(sorted.size() / 2)->y();

    const QPointF *end = points + pointCount;
    const QPointF *last = end - 1;

    QVector<QPointF> *bin[2] = { upper, lower };

    for (const QPointF *p = points; p < end; ++p) {
        int side = p->y() < splitY;
        int lastSide = last->y() < splitY;

        if (side != lastSide) {
            if (qFuzzyCompare(p->y(), splitY)) {
                bin[!side]->append(*p);
            } else if (qFuzzyCompare(last->y(), splitY)) {
                bin[side]->append(*last);
            } else {
                QPointF delta = *p - *last;
                QPointF intersection(p->x() + delta.x() * (splitY - p->y()) / delta.y(), splitY);

                bin[0]->append(intersection);
                bin[1]->append(intersection);
            }
        }

        bin[side]->append(*p);

        last = p;
    }

    // give up if we couldn't reduce the point count
    return upper->size() < pointCount && lower->size() < pointCount;
}

/*!
  \internal
 */
void QRasterPaintEngine::fillPolygon(const QPointF *points, int pointCount, PolygonDrawMode mode)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    const int maxPoints = 0xffff;

    // max amount of points that raster engine can reliably handle
    if (pointCount > maxPoints) {
        QVector<QPointF> upper, lower;

        if (splitPolygon(points, pointCount, &upper, &lower)) {
            fillPolygon(upper.constData(), upper.size(), mode);
            fillPolygon(lower.constData(), lower.size(), mode);
        } else
            qWarning("Polygon too complex for filling.");

        return;
    }

    // Compose polygon fill..,
    QVectorPath vp((const qreal *) points, pointCount, nullptr, QVectorPath::polygonFlags(mode));
    ensureOutlineMapper();
    QT_FT_Outline *outline = d->outlineMapper->convertPath(vp);

    // scanconvert.
    ProcessSpans brushBlend = d->getBrushFunc(d->outlineMapper->controlPointRect,
                                              &s->brushData);
    d->rasterize(outline, brushBlend, &s->brushData, d->rasterBuffer.data());
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawPolygon(const QPointF *points, int pointCount, PolygonDrawMode mode)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug(" - QRasterPaintEngine::drawPolygon(F), pointCount=%d", pointCount);
    for (int i=0; i<pointCount; ++i)
        qDebug() << "   - " << points[i];
#endif
    Q_ASSERT(pointCount >= 2);

    if (mode != PolylineMode && QVectorPath::isRect((const qreal *) points, pointCount)) {
        QRectF r(points[0], points[2]);
        drawRects(&r, 1);
        return;
    }

    ensurePen();
    if (mode != PolylineMode) {
        // Do the fill...
        ensureBrush();
        if (s->brushData.blend)
            fillPolygon(points, pointCount, mode);
    }

    // Do the outline...
    if (s->penData.blend) {
        QVectorPath vp((const qreal *) points, pointCount, nullptr, QVectorPath::polygonFlags(mode));
        if (s->flags.fast_pen) {
            QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
            stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
            stroker.drawPath(vp);
        } else {
            QPaintEngineEx::stroke(vp, s->lastPen);
        }
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawPolygon(const QPoint *points, int pointCount, PolygonDrawMode mode)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

#ifdef QT_DEBUG_DRAW
    qDebug(" - QRasterPaintEngine::drawPolygon(I), pointCount=%d", pointCount);
    for (int i=0; i<pointCount; ++i)
        qDebug() << "   - " << points[i];
#endif
    Q_ASSERT(pointCount >= 2);
    if (mode != PolylineMode && QVectorPath::isRect((const int *) points, pointCount)) {
        QRect r(points[0].x(),
                points[0].y(),
                points[2].x() - points[0].x(),
                points[2].y() - points[0].y());
        drawRects(&r, 1);
        return;
    }

    ensurePen();

    // Do the fill
    if (mode != PolylineMode) {
        ensureBrush();
        if (s->brushData.blend) {
            // Compose polygon fill..,
            ensureOutlineMapper();
            d->outlineMapper->beginOutline(mode == WindingMode ? Qt::WindingFill : Qt::OddEvenFill);
            d->outlineMapper->moveTo(*points);
            const QPoint *p = points;
            const QPoint *ep = points + pointCount - 1;
            do {
                d->outlineMapper->lineTo(*(++p));
            } while (p < ep);
            d->outlineMapper->endOutline();

            // scanconvert.
            ProcessSpans brushBlend = d->getBrushFunc(d->outlineMapper->controlPointRect,
                                                      &s->brushData);
            d->rasterize(d->outlineMapper->outline(), brushBlend, &s->brushData, d->rasterBuffer.data());
        }
    }

    // Do the outline...
    if (s->penData.blend) {
        int count = pointCount * 2;
        QVarLengthArray<qreal> fpoints(count);
        for (int i=0; i<count; ++i)
            fpoints[i] = ((const int *) points)[i];
        QVectorPath vp((qreal *) fpoints.data(), pointCount, nullptr, QVectorPath::polygonFlags(mode));

        if (s->flags.fast_pen) {
            QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
            stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
            stroker.drawPath(vp);
        } else {
            QPaintEngineEx::stroke(vp, s->lastPen);
        }
    }
}

/*!
    \internal
*/
void QRasterPaintEngine::drawPixmap(const QPointF &pos, const QPixmap &pixmap)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawPixmap(), pos=" << pos << " pixmap=" << pixmap.size() << "depth=" << pixmap.depth();
#endif

    QPlatformPixmap *pd = pixmap.handle();
    if (pd->classId() == QPlatformPixmap::RasterClass) {
        const QImage &image = static_cast<QRasterPlatformPixmap *>(pd)->image;
        if (image.depth() == 1) {
            Q_D(QRasterPaintEngine);
            QRasterPaintEngineState *s = state();
            if (s->matrix.type() <= QTransform::TxTranslate) {
                ensurePen();
                drawBitmap(pos + QPointF(s->matrix.dx(), s->matrix.dy()), image, &s->penData);
            } else {
                drawImage(pos, d->rasterBuffer->colorizeBitmap(image, s->pen.color()));
            }
        } else {
            QRasterPaintEngine::drawImage(pos, image);
        }
    } else {
        const QImage image = pixmap.toImage();
        if (pixmap.depth() == 1) {
            Q_D(QRasterPaintEngine);
            QRasterPaintEngineState *s = state();
            if (s->matrix.type() <= QTransform::TxTranslate) {
                ensurePen();
                drawBitmap(pos + QPointF(s->matrix.dx(), s->matrix.dy()), image, &s->penData);
            } else {
                drawImage(pos, d->rasterBuffer->colorizeBitmap(image, s->pen.color()));
            }
        } else {
            QRasterPaintEngine::drawImage(pos, image);
        }
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawPixmap(const QRectF &r, const QPixmap &pixmap, const QRectF &sr)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawPixmap(), r=" << r << " sr=" << sr << " pixmap=" << pixmap.size() << "depth=" << pixmap.depth();
#endif

    QPlatformPixmap* pd = pixmap.handle();
    if (pd->classId() == QPlatformPixmap::RasterClass) {
        const QImage &image = static_cast<QRasterPlatformPixmap *>(pd)->image;
        if (image.depth() == 1) {
            Q_D(QRasterPaintEngine);
            QRasterPaintEngineState *s = state();
            if (s->matrix.type() <= QTransform::TxTranslate
                && r.size() == sr.size()
                && r.size() == pixmap.size()) {
                ensurePen();
                drawBitmap(r.topLeft() + QPointF(s->matrix.dx(), s->matrix.dy()), image, &s->penData);
                return;
            } else {
                drawImage(r, d->rasterBuffer->colorizeBitmap(image, s->pen.color()), sr);
            }
        } else {
            drawImage(r, image, sr);
        }
    } else {
        QRect clippedSource = sr.toAlignedRect().intersected(pixmap.rect());
        const QImage image = pd->toImage(clippedSource);
        QRectF translatedSource = sr.translated(-clippedSource.topLeft());
        if (image.depth() == 1) {
            Q_D(QRasterPaintEngine);
            QRasterPaintEngineState *s = state();
            if (s->matrix.type() <= QTransform::TxTranslate
                && r.size() == sr.size()
                && r.size() == pixmap.size()) {
                ensurePen();
                drawBitmap(r.topLeft() + QPointF(s->matrix.dx(), s->matrix.dy()), image, &s->penData);
                return;
            } else {
                drawImage(r, d->rasterBuffer->colorizeBitmap(image, s->pen.color()), translatedSource);
            }
        } else {
            drawImage(r, image, translatedSource);
        }
    }
}

static inline int fast_ceil_positive(const qreal &v)
{
    const int iv = int(v);
    if (v - iv == 0)
        return iv;
    else
        return iv + 1;
}

static inline const QRect toAlignedRect_positive(const QRectF &rect)
{
    const int xmin = int(rect.x());
    const int xmax = int(fast_ceil_positive(rect.right()));
    const int ymin = int(rect.y());
    const int ymax = int(fast_ceil_positive(rect.bottom()));
    return QRect(xmin, ymin, xmax - xmin, ymax - ymin);
}

/*!
    \internal
*/
void QRasterPaintEngine::drawImage(const QPointF &p, const QImage &img)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawImage(), p=" <<  p << " image=" << img.size() << "depth=" << img.depth();
#endif

    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
    qreal scale = img.devicePixelRatio();

    if (scale > 1.0 ||  s->matrix.type() > QTransform::TxTranslate) {
        drawImage(QRectF(p.x(), p.y(), img.width() / scale, img.height() / scale),
                  img,
                  QRectF(0, 0, img.width(), img.height()));
    } else {

        const QClipData *clip = d->clip();
        QPointF pt(p.x() + s->matrix.dx(), p.y() + s->matrix.dy());

        if (d->canUseImageBlitting(d->rasterBuffer->compositionMode, img, pt, img.rect())) {
            if (!clip) {
                d->blitImage(pt, img, d->deviceRect);
                return;
            } else if (clip->hasRectClip) {
                d->blitImage(pt, img, clip->clipRect);
                return;
            }
        } else if (d->canUseFastImageBlending(d->rasterBuffer->compositionMode, img)) {
            SrcOverBlendFunc func = qBlendFunctions[d->rasterBuffer->format][img.format()];
            if (func) {
                if (!clip) {
                    d->drawImage(pt, img, func, d->deviceRect, s->intOpacity);
                    return;
                } else if (clip->hasRectClip) {
                    d->drawImage(pt, img, func, clip->clipRect, s->intOpacity);
                    return;
                }
            }
        }



        d->image_filler.clip = clip;
        d->image_filler.initTexture(&img, s->intOpacity, QTextureData::Plain, img.rect());
        if (!d->image_filler.blend)
            return;
        d->image_filler.dx = -pt.x();
        d->image_filler.dy = -pt.y();
        QRect rr = img.rect().translated(qRound(pt.x()), qRound(pt.y()));

        fillRect_normalized(rr, &d->image_filler, d);
    }

}

QRectF qt_mapRect_non_normalizing(const QRectF &r, const QTransform &t)
{
    return QRectF(r.topLeft() * t, r.bottomRight() * t);
}

namespace {
    enum RotationType {
        Rotation90,
        Rotation180,
        Rotation270,
        NoRotation
    };

    inline RotationType qRotationType(const QTransform &transform)
    {
        QTransform::TransformationType type = transform.type();

        if (type > QTransform::TxRotate)
            return NoRotation;

        if (type == QTransform::TxRotate && qFuzzyIsNull(transform.m11()) && qFuzzyCompare(transform.m12(), qreal(-1))
            && qFuzzyCompare(transform.m21(), qreal(1)) && qFuzzyIsNull(transform.m22()))
            return Rotation90;

        if (type == QTransform::TxScale && qFuzzyCompare(transform.m11(), qreal(-1)) && qFuzzyIsNull(transform.m12())
            && qFuzzyIsNull(transform.m21()) && qFuzzyCompare(transform.m22(), qreal(-1)))
            return Rotation180;

        if (type == QTransform::TxRotate && qFuzzyIsNull(transform.m11()) && qFuzzyCompare(transform.m12(), qreal(1))
            && qFuzzyCompare(transform.m21(), qreal(-1)) && qFuzzyIsNull(transform.m22()))
            return Rotation270;

        return NoRotation;
    }

    inline bool isPixelAligned(const QPointF &pt)
    {
        return QPointF(pt.toPoint()) == pt;
    }
    inline bool isPixelAligned(const QRectF &rect)
    {
        return QRectF(rect.toRect()) == rect;
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawImage(const QRectF &r, const QImage &img, const QRectF &sr,
                                   Qt::ImageConversionFlags)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawImage(), r=" << r << " sr=" << sr << " image=" << img.size() << "depth=" << img.depth();
#endif

    if (r.isEmpty())
        return;

    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
    Q_ASSERT(s);
    int sr_l = qFloor(sr.left());
    int sr_r = qCeil(sr.right()) - 1;
    int sr_t = qFloor(sr.top());
    int sr_b = qCeil(sr.bottom()) - 1;

    if (s->matrix.type() <= QTransform::TxScale && !s->flags.antialiased && sr_l == sr_r && sr_t == sr_b) {
        // as fillRect will apply the aliased coordinate delta we need to
        // subtract it here as we don't use it for image drawing
        QTransform old = s->matrix;

        if (s->flags.legacy_rounding)
            s->matrix = s->matrix * QTransform::fromTranslate(-aliasedCoordinateDelta, -aliasedCoordinateDelta);

        // Do whatever fillRect() does, but without premultiplying the color if it's already premultiplied.
        QRgb color = img.pixel(sr_l, sr_t);
        switch (img.format()) {
        case QImage::Format_ARGB32_Premultiplied:
        case QImage::Format_ARGB8565_Premultiplied:
        case QImage::Format_ARGB6666_Premultiplied:
        case QImage::Format_ARGB8555_Premultiplied:
        case QImage::Format_ARGB4444_Premultiplied:
        case QImage::Format_RGBA8888_Premultiplied:
        case QImage::Format_A2BGR30_Premultiplied:
        case QImage::Format_A2RGB30_Premultiplied:
            // Combine premultiplied color with the opacity set on the painter.
            d->solid_color_filler.solidColor = multiplyAlpha256(QRgba64::fromArgb32(color), s->intOpacity);
            break;
        default:
            d->solid_color_filler.solidColor = qPremultiply(combineAlpha256(QRgba64::fromArgb32(color), s->intOpacity));
            break;
        }

        if (d->solid_color_filler.solidColor.isTransparent() && s->composition_mode == QPainter::CompositionMode_SourceOver)
            return;

        d->solid_color_filler.clip = d->clip();
        d->solid_color_filler.adjustSpanMethods();
        fillRect(r, &d->solid_color_filler);

        s->matrix = old;
        return;
    }

    bool stretch_sr = r.width() != sr.width() || r.height() != sr.height();

    const QClipData *clip = d->clip();

    if (s->matrix.type() == QTransform::TxRotate
        && !stretch_sr
        && (!clip || clip->hasRectClip)
        && s->intOpacity == 256
        && (d->rasterBuffer->compositionMode == QPainter::CompositionMode_SourceOver
            || d->rasterBuffer->compositionMode == QPainter::CompositionMode_Source))
    {
        RotationType rotationType = qRotationType(s->matrix);
        const QPixelLayout::BPP plBpp = qPixelLayouts[d->rasterBuffer->format].bpp;

        if (rotationType != NoRotation && qMemRotateFunctions[plBpp][rotationType] && img.rect().contains(sr.toAlignedRect())) {
            QRectF transformedTargetRect = s->matrix.mapRect(r);

            if (d->canUseImageBlitting(d->rasterBuffer->compositionMode, img, transformedTargetRect.topRight(), sr)) {
                QRect clippedTransformedTargetRect = transformedTargetRect.toRect().intersected(clip ? clip->clipRect : d->deviceRect);
                if (clippedTransformedTargetRect.isNull())
                    return;

                QRectF clippedTargetRect = s->matrix.inverted().mapRect(QRectF(clippedTransformedTargetRect));

                QRect clippedSourceRect
                    = QRectF(sr.x() + clippedTargetRect.x() - r.x(), sr.y() + clippedTargetRect.y() - r.y(),
                            clippedTargetRect.width(), clippedTargetRect.height()).toRect();

                clippedSourceRect = clippedSourceRect.intersected(img.rect());

                const qsizetype dbpl = d->rasterBuffer->bytesPerLine();
                const qsizetype sbpl = img.bytesPerLine();

                uchar *dst = d->rasterBuffer->buffer();
                uint bpp = img.depth() >> 3;

                const uchar *srcBase = img.bits() + clippedSourceRect.y() * sbpl + clippedSourceRect.x() * bpp;
                uchar *dstBase = dst + clippedTransformedTargetRect.y() * dbpl + clippedTransformedTargetRect.x() * bpp;

                uint cw = clippedSourceRect.width();
                uint ch = clippedSourceRect.height();

                qMemRotateFunctions[plBpp][rotationType](srcBase, cw, ch, sbpl, dstBase, dbpl);

                return;
            }
        }
    }

    if (s->matrix.type() > QTransform::TxTranslate || stretch_sr) {

        QRectF targetBounds = s->matrix.mapRect(r);
        bool exceedsPrecision = r.width() > 0x7fff
                             || r.height() > 0x7fff
                             || targetBounds.left() < -0x7fff
                             || targetBounds.top() < -0x7fff
                             || targetBounds.right() > 0x7fff
                             || targetBounds.bottom() > 0x7fff
                             || targetBounds.width() > 0x7fff
                             || targetBounds.height() > 0x7fff
                             || s->matrix.m11() >= 512
                             || s->matrix.m22() >= 512;
        if (!exceedsPrecision && d->canUseFastImageBlending(d->rasterBuffer->compositionMode, img)) {
            if (s->matrix.type() > QTransform::TxScale) {
                SrcOverTransformFunc func = qTransformFunctions[d->rasterBuffer->format][img.format()];
                // The fast transform methods doesn't really work on small targets, see QTBUG-93475
                // And it can't antialias the edges
                if (func && (!clip || clip->hasRectClip) && !s->flags.antialiased && targetBounds.width() >= 16 && targetBounds.height() >= 16) {
                    func(d->rasterBuffer->buffer(), d->rasterBuffer->bytesPerLine(), img.bits(),
                         img.bytesPerLine(), r, sr, !clip ? d->deviceRect : clip->clipRect,
                         s->matrix, s->intOpacity);
                    return;
                }
            } else {
                // Test for optimized high-dpi case: 2x source on 2x target. (Could be generalized to nX.)
                bool sourceRect2x = r.width() * 2 == sr.width() && r.height() * 2 == sr.height();
                bool scale2x = (s->matrix.m11() == qreal(2)) && (s->matrix.m22() == qreal(2));
                if (s->matrix.type() == QTransform::TxScale && sourceRect2x && scale2x) {
                    SrcOverBlendFunc func = qBlendFunctions[d->rasterBuffer->format][img.format()];
                    if (func) {
                        QPointF pt(r.x() * 2 + s->matrix.dx(), r.y() * 2 + s->matrix.dy());
                        if (!clip) {
                            d->drawImage(pt, img, func, d->deviceRect, s->intOpacity, sr.toRect());
                            return;
                        } else if (clip->hasRectClip) {
                            d->drawImage(pt, img, func, clip->clipRect, s->intOpacity, sr.toRect());
                            return;
                        }
                    }
                }
                SrcOverScaleFunc func = qScaleFunctions[d->rasterBuffer->format][img.format()];
                if (func && (!clip || clip->hasRectClip)) {
                    const QRectF target = qt_mapRect_non_normalizing(r, s->matrix);
                    const QRect bounds = !clip ? d->deviceRect : clip->clipRect;
                    const auto scale = [&](const QRect &area) {
                        func(d->rasterBuffer->buffer(), d->rasterBuffer->bytesPerLine(),
                             img.constBits(), img.bytesPerLine(), img.height(), target, sr, area, s->intOpacity);
                    };
                    // Rebase only if the 16.16 vertical sampling step is exact.
                    const qreal step = target.height() > 0 ? sr.height() * 65536 / target.height() : 0;
                    if (step > 0 && step < INT_MAX && step == int(step)
                        && target.top() == int(target.top()) && img.depth() == 32
                        && bounds.height() >= 64 && qint64(bounds.width()) * bounds.height() >= 512 * 1024
                        && separateBuffers(d->rasterBuffer.data(), img.constBits(), img.bytesPerLine(), img.height())) {
                        rasterRows(bounds.height(), [&](int y, int n) {
                            scale(QRect(bounds.x(), bounds.y() + y, bounds.width(), n));
                        });
                    } else {
                        scale(bounds);
                    }
                    return;
                }
            }
        }

        QTransform copy = s->matrix;
        copy.translate(r.x(), r.y());
        if (stretch_sr)
            copy.scale(r.width() / sr.width(), r.height() / sr.height());
        copy.translate(-sr.x(), -sr.y());

        d->image_filler_xform.clip = clip;
        d->image_filler_xform.initTexture(&img, s->intOpacity, QTextureData::Plain, toAlignedRect_positive(sr));
        if (!d->image_filler_xform.blend)
            return;
        d->image_filler_xform.setupMatrix(copy, s->flags.bilinear);

        if (!s->flags.antialiased && s->matrix.type() == QTransform::TxScale) {
            QRectF rr = s->matrix.mapRect(r);

            const int x1 = qRound(rr.x());
            const int y1 = qRound(rr.y());
            const int x2 = qRound(rr.right());
            const int y2 = qRound(rr.bottom());

            fillRect_normalized(QRect(x1, y1, x2-x1, y2-y1), &d->image_filler_xform, d);
            return;
        }

#ifdef QT_FAST_SPANS
        ensureRasterState();
        if (s->flags.tx_noshear || s->matrix.type() == QTransform::TxScale) {
            d->initializeRasterizer(&d->image_filler_xform);
            d->rasterizer->setAntialiased(s->flags.antialiased);
            d->rasterizer->setLegacyRoundingEnabled(s->flags.legacy_rounding);

            const QPointF offs = s->flags.legacy_rounding ? QPointF(aliasedCoordinateDelta, aliasedCoordinateDelta) : QPointF();

            const QRectF &rect = r.normalized();
            const QPointF a = s->matrix.map((rect.topLeft() + rect.bottomLeft()) * 0.5f) - offs;
            const QPointF b = s->matrix.map((rect.topRight() + rect.bottomRight()) * 0.5f) - offs;

            if (s->flags.tx_noshear)
                d->rasterizer->rasterizeLine(a, b, rect.height() / rect.width());
            else
                d->rasterizer->rasterizeLine(a, b, qAbs((s->matrix.m22() * rect.height()) / (s->matrix.m11() * rect.width())));
            return;
        }
#endif
        const qreal offs = s->flags.legacy_rounding ? aliasedCoordinateDelta : qreal(0);
        QPainterPath path;
        path.addRect(r);
        QTransform m = s->matrix;
        s->matrix = QTransform(m.m11(), m.m12(), m.m13(),
                               m.m21(), m.m22(), m.m23(),
                               m.m31() - offs, m.m32() - offs, m.m33());
        fillPath(path, &d->image_filler_xform);
        s->matrix = m;
    } else {
        QPointF pt(r.x() + s->matrix.dx(), r.y() + s->matrix.dy());
        if (d->canUseImageBlitting(d->rasterBuffer->compositionMode, img, pt, sr)) {
            if (!clip) {
                d->blitImage(pt, img, d->deviceRect, sr.toRect());
                return;
            } else if (clip->hasRectClip) {
                d->blitImage(pt, img, clip->clipRect, sr.toRect());
                return;
            }
        } else if (d->canUseFastImageBlending(d->rasterBuffer->compositionMode, img)) {
            SrcOverBlendFunc func = qBlendFunctions[d->rasterBuffer->format][img.format()];
            if (func) {
                if (!clip) {
                    d->drawImage(pt, img, func, d->deviceRect, s->intOpacity, sr.toRect());
                    return;
                } else if (clip->hasRectClip) {
                    d->drawImage(pt, img, func, clip->clipRect, s->intOpacity, sr.toRect());
                    return;
                }
            }
        }

        d->image_filler.clip = clip;
        d->image_filler.initTexture(&img, s->intOpacity, QTextureData::Plain, toAlignedRect_positive(sr));
        if (!d->image_filler.blend)
            return;
        d->image_filler.dx = -(r.x() + s->matrix.dx()) + sr.x();
        d->image_filler.dy = -(r.y() + s->matrix.dy()) + sr.y();

        QRectF rr = r;
        rr.translate(s->matrix.dx(), s->matrix.dy());

        const int x1 = qRound(rr.x());
        const int y1 = qRound(rr.y());
        const int x2 = qRound(rr.right());
        const int y2 = qRound(rr.bottom());

        fillRect_normalized(QRect(x1, y1, x2-x1, y2-y1), &d->image_filler, d);
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawTiledPixmap(const QRectF &r, const QPixmap &pixmap, const QPointF &sr)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawTiledPixmap(), r=" << r << "pixmap=" << pixmap.size();
#endif
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();
    Q_ASSERT(s);

    QImage image;

    QPlatformPixmap *pd = pixmap.handle();
    if (pd->classId() == QPlatformPixmap::RasterClass) {
        image = static_cast<QRasterPlatformPixmap *>(pd)->image;
    } else {
        image = pixmap.toImage();
    }

    if (image.depth() == 1)
        image = d->rasterBuffer->colorizeBitmap(image, s->pen.color());

    const qreal pixmapDevicePixelRatio = pixmap.devicePixelRatio();
    if (s->matrix.type() > QTransform::TxTranslate || pixmapDevicePixelRatio > qreal(1.0)) {
        QTransform copy = s->matrix;
        copy.translate(r.x(), r.y());
        copy.translate(-sr.x(), -sr.y());
        const qreal inverseDpr = qreal(1.0) / pixmapDevicePixelRatio;
        copy.scale(inverseDpr, inverseDpr);
        d->image_filler_xform.clip = d->clip();
        d->image_filler_xform.initTexture(&image, s->intOpacity, QTextureData::Tiled);
        if (!d->image_filler_xform.blend)
            return;
        d->image_filler_xform.setupMatrix(copy, s->flags.bilinear);

#ifdef QT_FAST_SPANS
        ensureRasterState();
        if (s->flags.tx_noshear || s->matrix.type() == QTransform::TxScale) {
            d->initializeRasterizer(&d->image_filler_xform);
            d->rasterizer->setAntialiased(s->flags.antialiased);
            d->rasterizer->setLegacyRoundingEnabled(s->flags.legacy_rounding);

            const QRectF &rect = r.normalized();
            const QPointF a = s->matrix.map((rect.topLeft() + rect.bottomLeft()) * 0.5f);
            const QPointF b = s->matrix.map((rect.topRight() + rect.bottomRight()) * 0.5f);
            if (s->flags.tx_noshear)
                d->rasterizer->rasterizeLine(a, b, rect.height() / rect.width());
            else
                d->rasterizer->rasterizeLine(a, b, qAbs((s->matrix.m22() * rect.height()) / (s->matrix.m11() * rect.width())));
            return;
        }
#endif
        QPainterPath path;
        path.addRect(r);
        fillPath(path, &d->image_filler_xform);
    } else {
        d->image_filler.clip = d->clip();

        d->image_filler.initTexture(&image, s->intOpacity, QTextureData::Tiled);
        if (!d->image_filler.blend)
            return;
        d->image_filler.dx = -(r.x() + s->matrix.dx()) + sr.x();
        d->image_filler.dy = -(r.y() + s->matrix.dy()) + sr.y();

        QRectF rr = r;
        rr.translate(s->matrix.dx(), s->matrix.dy());
        fillRect_normalized(rr.normalized().toRect(), &d->image_filler, d);
    }
}


//QWS hack
static inline bool monoVal(const uchar* s, int x)
{
    return  (s[x>>3] << (x&7)) & 0x80;
}

/*!
    \internal
 */
QRasterBuffer *QRasterPaintEngine::rasterBuffer()
{
    Q_D(QRasterPaintEngine);
    return d->rasterBuffer.data();
}

/*!
    \internal
*/
void QRasterPaintEngine::alphaPenBlt(const void* src, int bpl, int depth, int rx,int ry,int w,int h, bool useGammaCorrection)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    if (!s->penData.blend)
        return;

    QRasterBuffer *rb = d->rasterBuffer.data();

    const QRect rect(rx, ry, w, h);
    const QClipData *clip = d->clip();
    bool unclipped = false;
    if (clip) {
        // inlined QRect::intersects
        const bool intersects = qMax(clip->xmin, rect.left()) <= qMin(clip->xmax - 1, rect.right())
                                && qMax(clip->ymin, rect.top()) <= qMin(clip->ymax - 1, rect.bottom());

        if (clip->hasRectClip) {
            unclipped = rx > clip->xmin
                        && rx + w < clip->xmax
                        && ry > clip->ymin
                        && ry + h < clip->ymax;
        }

        if (!intersects)
            return;
    } else {
        // inlined QRect::intersects
        const bool intersects = qMax(0, rect.left()) <= qMin(rb->width() - 1, rect.right())
                                && qMax(0, rect.top()) <= qMin(rb->height() - 1, rect.bottom());
        if (!intersects)
            return;

        // inlined QRect::contains
        const bool contains = rect.left() >= 0 && rect.right() < rb->width()
                              && rect.top() >= 0 && rect.bottom() < rb->height();

        unclipped = contains && d->isUnclipped_normalized(rect);
    }

    ProcessSpans blend = unclipped ? s->penData.unclipped_blend : s->penData.blend;
    const uchar * scanline = static_cast<const uchar *>(src);

    if (s->flags.fast_text) {
        if (unclipped) {
            if (depth == 1) {
                if (s->penData.bitmapBlit) {
                    s->penData.bitmapBlit(rb, rx, ry, s->penData.solidColor,
                                          scanline, w, h, bpl);
                    return;
                }
            } else if (depth == 8) {
                if (s->penData.alphamapBlit) {
                    s->penData.alphamapBlit(rb, rx, ry, s->penData.solidColor,
                                            scanline, w, h, bpl, nullptr, useGammaCorrection);
                    return;
                }
            } else if (depth == 32) {
                // (A)RGB Alpha mask where the alpha component is not used.
                if (s->penData.alphaRGBBlit) {
                    s->penData.alphaRGBBlit(rb, rx, ry, s->penData.solidColor,
                                            (const uint *) scanline, w, h, bpl / 4, nullptr, useGammaCorrection);
                    return;
                }
            }
        } else if ((depth == 8 && s->penData.alphamapBlit) || (depth == 32 && s->penData.alphaRGBBlit)) {
            // (A)RGB Alpha mask where the alpha component is not used.
            if (!clip) {
                int nx = qMax(0, rx);
                int ny = qMax(0, ry);

                // Move scanline pointer to compensate for moved x and y
                int xdiff = nx - rx;
                int ydiff = ny - ry;
                scanline += ydiff * bpl;
                scanline += xdiff * (depth == 32 ? 4 : 1);

                w -= xdiff;
                h -= ydiff;

                if (nx + w > d->rasterBuffer->width())
                    w = d->rasterBuffer->width() - nx;
                if (ny + h > d->rasterBuffer->height())
                    h = d->rasterBuffer->height() - ny;

                rx = nx;
                ry = ny;
            }
            if (depth == 8)
                s->penData.alphamapBlit(rb, rx, ry, s->penData.solidColor,
                                        scanline, w, h, bpl, clip, useGammaCorrection);
            else if (depth == 32)
                s->penData.alphaRGBBlit(rb, rx, ry, s->penData.solidColor,
                                        (const uint *) scanline, w, h, bpl / 4, clip, useGammaCorrection);
            return;
        }
    }

    int x0 = 0;
    if (rx < 0) {
        x0 = -rx;
        w -= x0;
    }

    int y0 = 0;
    if (ry < 0) {
        y0 = -ry;
        scanline += bpl * y0;
        h -= y0;
    }

    w = qMin(w, rb->width() - qMax(0, rx));
    h = qMin(h, rb->height() - qMax(0, ry));

    if (w <= 0 || h <= 0)
        return;

    const int NSPANS = 256;
    QSpan spans[NSPANS];
    int current = 0;

    const int x1 = x0 + w;
    const int y1 = y0 + h;

    if (depth == 1) {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ) {
                if (!monoVal(scanline, x)) {
                    ++x;
                    continue;
                }

                if (current == NSPANS) {
                    blend(current, spans, &s->penData);
                    current = 0;
                }
                spans[current].x = x + rx;
                spans[current].y = y + ry;
                spans[current].coverage = 255;
                int len = 1;
                ++x;
                // extend span until we find a different one.
                while (x < x1 && monoVal(scanline, x)) {
                    ++x;
                    ++len;
                }
                spans[current].len = len;
                ++current;
            }
            scanline += bpl;
        }
    } else if (depth == 8) {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ) {
                // Skip those with 0 coverage
                if (scanline[x] == 0) {
                    ++x;
                    continue;
                }

                if (current == NSPANS) {
                    blend(current, spans, &s->penData);
                    current = 0;
                }
                int coverage = scanline[x];
                spans[current].x = x + rx;
                spans[current].y = y + ry;
                spans[current].coverage = coverage;
                int len = 1;
                ++x;

                // extend span until we find a different one.
                while (x < x1 && scanline[x] == coverage) {
                    ++x;
                    ++len;
                }
                spans[current].len = len;
                ++current;
            }
            scanline += bpl;
        }
    } else { // 32-bit alpha...
        const uint *sl = (const uint *) scanline;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ) {
                // Skip those with 0 coverage
                if ((sl[x] & 0x00ffffff) == 0) {
                    ++x;
                    continue;
                }

                if (current == NSPANS) {
                    blend(current, spans, &s->penData);
                    current = 0;
                }
                uint rgbCoverage = sl[x];
                int coverage = qGreen(rgbCoverage);
                spans[current].x = x + rx;
                spans[current].y = y + ry;
                spans[current].coverage = coverage;
                int len = 1;
                ++x;

                // extend span until we find a different one.
                while (x < x1 && sl[x] == rgbCoverage) {
                    ++x;
                    ++len;
                }
                spans[current].len = len;
                ++current;
            }
            sl += bpl / sizeof(uint);
        }
    }
//     qDebug() << "alphaPenBlt: num spans=" << current
//              << "span:" << spans->x << spans->y << spans->len << spans->coverage;
        // Call span func for current set of spans.
    if (current != 0)
        blend(current, spans, &s->penData);
}

#ifdef Q_OS_WIN
// A32 caches normally ignore the pen. The raw cache is independent of
// colour. Keep both legacy ink caches separate for older QPA plugins.
static const char lightInkCache = 0;
static const char darkInkCache = 1;
static const char rawInkCache = 2;
static const char directInkCache = 3;
static thread_local const void *currentInkCache = nullptr;
static thread_local QWindowsTextMask currentMask = QWindowsTextMask::Default;

QWindowsTextMask qt_windowsTextMask()
{
    return currentMask;
}

extern "C" Q_GUI_EXPORT bool qt_pixpin_fillingRawInkCache()
{
    return currentInkCache == &rawInkCache || currentInkCache == &directInkCache;
}

extern "C" Q_GUI_EXPORT bool qt_pixpin_directTextMask()
{
    return currentInkCache == &directInkCache;
}

static QWindowsTextMask windowsTextMask()
{
    const QByteArray mode = qgetenv("PIXPIN_QT_FONT_EDGES");
    if (mode == "v8" || mode == "gray")
        return QWindowsTextMask::Default;
    if (mode == "neutral")
        return QWindowsTextMask::Neutral;
#if !defined(Q_OS_WINRT)
    BOOL enabled = FALSE;
    if (!SystemParametersInfo(SPI_GETFONTSMOOTHING, 0, &enabled, 0) || !enabled)
        return QWindowsTextMask::Neutral;
    if (mode == "rgb")
        return QWindowsTextMask::Rgb;
    if (mode == "bgr")
        return QWindowsTextMask::Bgr;

    // Qt's raster glyph cache has no target monitor. Use neutral edges
    // when the desktop may contain non-horizontal stripes.
    if (GetSystemMetrics(SM_REMOTESESSION))
        return QWindowsTextMask::Neutral;
    DISPLAY_DEVICEW device = {};
    device.cb = sizeof(device);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i) {
        if (!(device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;
        DEVMODEW settings = {};
        settings.dmSize = sizeof(settings);
        if (!EnumDisplaySettingsW(device.DeviceName, ENUM_CURRENT_SETTINGS, &settings)
                || settings.dmDisplayOrientation != DMDO_DEFAULT)
            return QWindowsTextMask::Neutral;
    }
    UINT order = 0;
    if (SystemParametersInfo(SPI_GETFONTSMOOTHINGORIENTATION, 0, &order, 0)) {
        if (order == FE_FONTSMOOTHINGORIENTATIONRGB)
            return QWindowsTextMask::Rgb;
        if (order == FE_FONTSMOOTHINGORIENTATIONBGR)
            return QWindowsTextMask::Bgr;
    }
#endif
    return QWindowsTextMask::Neutral;
}
static void blitLcdMask(QRasterBuffer *buffer, const QImage &image, const QRect &slice,
                        QPoint topLeft, QRgb color)
{
    qt_blitLcdMask(buffer->scanLine(slice.y()) + slice.x() * 4, buffer->bytesPerLine(),
                   image, slice.translated(-topLeft), color);
}

// Cache an entire DirectWrite analysis together. Every mask has its own
// key and bearings, but only one allocation owns the packed pixels.
struct WindowsGlyphCache : QFontEngineGlyphCache
{
    // A full CJK working set can exceed the small transformed-mask cache.
    // Only the unscaled strike (translations share it) gets the larger
    // ceiling. No memory is reserved until masks are actually inserted.
    WindowsGlyphCache(const QTransform &matrix, qreal pixelSize)
        : QFontEngineGlyphCache(QFontEngine::Format_A32, matrix),
          pages((matrix.type() <= QTransform::TxTranslate && pixelSize <= 24 ? 8 : 3) * 1024 * 1024)
    {}

    struct Page;
    struct Mask {
        quint64 key;
        Page *page;
        QRect bounds;
        int x;
    };

    struct StripIndex {
        explicit StripIndex(QHash<quint64, Mask> &map) : aliases(map) {}
        QHash<quint64, Mask> &aliases;
        QVarLengthArray<quint64, QWindowsGlyphBatch::Count - 1> keys;
        ~StripIndex()
        {
            for (quint64 key : keys)
                aliases.remove(key);
        }
    };

    // The first glyph is the LRU key. Only packed batches need aliases,
    // so a standalone glyph still costs a single cache node.
    struct Page {
        QImage image;
        Mask first;
        QSharedPointer<StripIndex> index;
    };

    struct Job {
        quint64 key;
        QFixed phase;
        QImage image;
        QRect bounds;
        int count = 1;
    };

    // Pages are destroyed before the non-owning index and hot entries.
    const Mask *recent[256] = {};
    QHash<quint64, Mask> aliases;
    QRasterNodeCache<quint64, Page> pages;
    const QWindowsGlyphBatch *batch = nullptr;
    bool parallel = false;
    bool raw = false;
    bool positioned = false;
    bool subpixelY = false;

    static uint slot(quint64 key)
    {
        return ((uint(key >> 32) ^ uint(key) ^ (uint(key) >> 25)) * 2654435769u) >> 24;
    }

    const Mask *find(quint64 key)
    {
        auto &entry = recent[slot(key)];
        if (entry && entry->key == key)
            return entry;
        if (!aliases.isEmpty()) {
            const auto it = aliases.constFind(key);
            if (it != aliases.cend()) {
                // Touching any slice promotes the owning strip in the LRU.
                pages.object(it->page->first.key);
                entry = &it.value();
                return entry;
            }
        }
        const Page *page = pages.object(key);
        entry = page ? &page->first : nullptr;
        return entry;
    }

    void insert(Job *jobs)
    {
        const int count = jobs->count;
        if (jobs->image.sizeInBytes() > 256 * 1024)
            return;
        // Charge the pixels once, plus the image, LRU node and slice index.
        const int cost = int(jobs->image.sizeInBytes()) + 240 + 80 * (count - 1);
        if (pages.needsTrim(cost))
            std::fill_n(recent, 256, nullptr);
        auto *page = pages.allocate(jobs->key, cost);
        page->image = std::move(jobs->image);
        page->first = {jobs->key, page, jobs->bounds, 0};
        recent[slot(jobs->key)] = &page->first;
        if (count == 1)
            return;
        Q_ASSERT(count == QWindowsGlyphBatch::Count);
        page->index = QSharedPointer<StripIndex>::create(aliases);
        int x = jobs->bounds.width();
        for (int j = 1; j < count; ++j) {
            const auto key = jobs[j].key;
            page->index->keys.append(key);
            auto &mask = aliases[key];
            mask = {key, page, jobs[j].bounds, x};
            recent[slot(key)] = &mask;
            x += mask.bounds.width();
        }
    }
};

static WindowsGlyphCache *windowsGlyphCache(QFontEngine *engine, const QTransform &matrix)
{
    static const char context = 3;
    auto *strike = static_cast<WindowsGlyphCache *>(engine->glyphCache(
            &context, QFontEngine::Format_A32, matrix));
    if (!strike) {
        strike = new WindowsGlyphCache(matrix, engine->fontDef.pixelSize);
        // These capabilities are fixed when the backend creates the face.
        const auto features = engine->userData().toMap();
        strike->raw = features.value(QStringLiteral("rawTextCoverage")).toBool();
        strike->subpixelY = features.value(QStringLiteral("subpixelYCoverage")).toBool();
        strike->positioned = features.value(QStringLiteral("positionedTextCoverage")).toBool();
        strike->batch = static_cast<const QWindowsGlyphBatch *>(
                features.value(QWindowsGlyphBatch::key()).value<void *>());
        strike->parallel = features.value(QStringLiteral("parallelTextCoverage")).toBool();
        engine->setGlyphCache(&context, strike);
    }
    return strike;
}

static void drawLcdGlyphs(QRasterBuffer *buffer, const QClipData *clip, QFontEngine *engine,
                          const QTransform &matrix, QRgb ink, QWindowsTextMask order,
                          const glyph_t *glyphs, const QFixedPoint *positions, int count,
                          WindowsGlyphCache *strike)
{
    QRect visible(0, 0, buffer->width(), buffer->height());
    if (clip)
        visible &= clip->clipRect;
    // Large grayscale glyphs can be composited directly as premultiplied
    // source images. Cache the complete ink colour only for those masks.
    const auto blend = order == QWindowsTextMask::GrayOutline
            ? qBlendFunctions[buffer->format][QImage::Format_ARGB32_Premultiplied] : nullptr;
    const quint64 transfer = blend ? (ink & 0xffffff) : order == QWindowsTextMask::GrayOutline
            ? (qGray(ink) & 0xe0) | 1 : (order == QWindowsTextMask::Bgr ? 0x1000000 : 0) | (ink & 0xe0e0e0);
    // DirectWrite's quarter-pixel phases leave four low bits free. Use
    // them for the vertical phase and the premultiplied format flag.
    const bool vertical = matrix.type() == QTransform::TxRotate && strike->subpixelY;
    const auto yPhase = [&](int i) { return (((positions[i].y.value() & 63) + 8) & 63) >> 4; };
    const auto xPhase = [&](int i) {
        return vertical ? QFixed::fromFixed(((positions[i].x.value() & 63) + 8) & 48)
                        : engine->subPixelPositionForX(positions[i].x);
    };
    const auto maskKey = [&](int i, QFixed phase) {
        return (quint64(glyphs[i]) << 32) | (quint64(phase.value()) << 25) | transfer
                | (vertical ? quint64(yPhase(i)) << 25 : 0) | (blend ? quint64(1) << 27 : 0);
    };
    const auto blit = [&](int i, const QImage &image, QRect bounds, int column) {
        const QSize size = bounds.size();
        const QPoint offset = bounds.topLeft();
        if (size.isEmpty())
            return;
        const auto origin = [](QFixed v) { return qFloor(v) + ((v.value() & 63) >= 56); };
        const int x = vertical ? origin(positions[i].x) : qFloor(positions[i].x);
        const int y = vertical ? origin(positions[i].y) : qRound(positions[i].y);
        const QPoint start(x + offset.x(), y + offset.y());
        const QRect rect(start, size);
        if (blend) {
            const auto slice = visible.intersected(rect);
            if (!slice.isEmpty()) {
                const auto *src = image.constScanLine(slice.y() - start.y()) + 4 * (slice.x() - start.x());
                blend(buffer->scanLine(slice.y()) + slice.x() * 4, buffer->bytesPerLine(), src,
                      image.bytesPerLine(), slice.width(), slice.height(), 256);
            }
            return;
        }
        if (visible.contains(rect)) {
            qt_blitLcdMask(buffer->scanLine(start.y()) + start.x() * 4, buffer->bytesPerLine(),
                           image, QRect(QPoint(column, 0), size), ink);
            return;
        }
        const QRect slice = visible.intersected(rect);
        if (!slice.isEmpty())
            blitLcdMask(buffer, image, slice, start - QPoint(column, 0), ink);
    };
    for (int i = 0; i < count;) {
        const QFixed phase = xPhase(i);
        const quint64 key = maskKey(i, phase);
        if (const auto *mask = strike->find(key)) {
            blit(i++, mask->page->image, mask->bounds, mask->x);
            continue;
        }

        // Only a backend explicitly supporting concurrent raw masks can
        // participate. Keep all cache access and compositing on this thread.
        using Job = WindowsGlyphCache::Job;
        QVarLengthArray<Job, 32> jobs;
        jobs.append({key, phase, {}});
#if QT_CONFIG(thread)
        // The cost of a large mask amortizes worker wakeups even for
        // short runs. Bound the number of pending images by device size.
        const qreal extent = engine->fontDef.pixelSize * qMax(qAbs(matrix.m11()) + qAbs(matrix.m12()),
                                                              qAbs(matrix.m21()) + qAbs(matrix.m22()));
        if (strike->parallel && count - i >= 8 && extent <= 192
                && (extent > 64 || rasterThreadPool.exists() || count > 32
                    || strike->pages.size() + strike->aliases.size() >= 32)) {
            const int limit = extent <= 32 ? 512 : extent <= 96 ? 32 : 8;
            if (limit > 32 && count - i > 32)
                jobs.reserve(qMin(limit, count - i));
            // Check exact keys only on a possible collision in this batch.
            quint64 seen[32] = {};
            const auto remember = [&](quint64 id) {
                const uint index = ((uint(id >> 32) ^ uint(id >> 25)) * 2654435769u) >> 21;
                const auto bit = quint64(1) << (index & 63);
                auto &word = seen[index >> 6];
                const bool present = (word & bit) != 0;
                word |= bit;
                return present;
            };
            remember(key);
            while (jobs.size() < limit && i + jobs.size() < count) {
                const int n = i + jobs.size();
                const QFixed x = xPhase(n);
                const quint64 id = maskKey(n, x);
                if (strike->pages.contains(id) || strike->aliases.contains(id)
                        || (remember(id) && std::any_of(jobs.cbegin(), jobs.cend(),
                        [id](const Job &job) { return id == job.key; })))
                    break;
                jobs.append({id, x, {}});
            }
        }
#endif
        const auto prepare = [ink, order, blend](Job &job) {
            if (!job.image.isNull()) {
                job.image.reinterpretAsFormat(QImage::Format_ARGB32);
                auto *pixels = reinterpret_cast<QRgb *>(job.image.bits());
                const int length = job.image.width() * job.image.height();
                qt_prepareLcdMask(pixels, pixels, length, ink, order, nullptr);
                if (blend) {
                    if (ink != 0xffffffff) {
                        for (int i = 0; i < length; ++i)
                            pixels[i] = BYTE_MUL(ink, qAlpha(pixels[i]));
                    }
                    job.image.reinterpretAsFormat(QImage::Format_ARGB32_Premultiplied);
                }
            }
        };
        const auto rasterize = [&, matrix](int n) {
            auto &job = jobs[n];
            if (vertical) {
                // Match the precision of the device strike matrix, keeping
                // the actual glyph positions at their original precision.
                const auto relax = [](qreal v) { return std::floor(v * 1024 + 0.5) / 1024; };
                const QTransform transform(relax(matrix.m11()), relax(matrix.m12()),
                                           relax(matrix.m21()), relax(matrix.m22()), 0, yPhase(i + n) * 0.25);
                job.image = engine->alphaRGBMapForGlyph(glyphs[i + n], job.phase, transform);
            } else {
                job.image = engine->alphaRGBMapForGlyph(glyphs[i + n], job.phase, matrix);
            }
            prepare(job);
            job.bounds = QRect(job.image.offset(), job.image.size());
        };
        if (jobs.size() < 8) {
            QScopedValueRollback<const void *> raw(currentInkCache, &directInkCache);
            for (int n = 0; n < jobs.size(); ++n)
                rasterize(n);
        } else {
            QAtomicInt next(0);
            const bool batched = strike->batch && jobs.size() >= 64
                    && order != QWindowsTextMask::GrayOutline && matrix.type() <= QTransform::TxScale;
            const int step = batched ? int(QWindowsGlyphBatch::Count) : 1;
            int workers = jobs.size() >= 96 || (blend && engine->fontDef.pixelSize > 96) ? 7 : 3;
            if (batched)
                workers = qMin(workers, strike->batch->workerLimit);
            runRasterBatch(jobs.size(), [&, rasterize, matrix] {
                QScopedValueRollback<const void *> raw(currentInkCache, &directInkCache);
                for (;;) {
                    const int n = next.fetchAndAddRelaxed(step);
                    if (n >= jobs.size())
                        return;
                    const int end = qMin(n + step, jobs.size());
                    if (end - n == QWindowsGlyphBatch::Count) {
                        QFixed phases[QWindowsGlyphBatch::Count];
                        for (int j = n; j < end; ++j)
                            phases[j - n] = jobs[j].phase;
                        QWindowsGlyphBatch::Strip strip;
                        if (strike->batch->render(engine, glyphs + i + n, phases, matrix, &strip,
                                                  QWindowsGlyphBatch::convert, ink, order == QWindowsTextMask::Bgr)) {
                            jobs[n].image = std::move(strip.image);
                            jobs[n].count = QWindowsGlyphBatch::Count;
                            for (int j = n; j < end; ++j)
                                jobs[j].bounds = strip.bounds[j - n];
                            continue;
                        }
                    }
                    for (int j = n; j < end; ++j)
                        rasterize(j);
                }
            }, workers);
        }
        for (int n = 0; n < jobs.size(); n += jobs[n].count) {
            int x = 0;
            for (int j = n; j < n + jobs[n].count; ++j) {
                blit(i++, jobs[n].image, jobs[j].bounds, x);
                x += jobs[j].bounds.width();
            }
            strike->insert(&jobs[n]);
        }
    }
}

#endif

// A font engine owns its identity, including the fallback slots of a multi
// engine. A recycled engine address must never find an old run's mask.
struct OutlineFontId : QFontEngineGlyphCache
{
    OutlineFontId() : QFontEngineGlyphCache(QFontEngine::Format_A8, QTransform())
    {
        static QAtomicInteger<quint64> next(0);
        id = QSharedPointer<quint64>::create(next.fetchAndAddRelaxed(1));
    }
    QSharedPointer<quint64> id;
};

struct OutlineInk
{
    QRgb color;
#ifdef Q_OS_WIN
    QWindowsTextMask mask;
    const uchar *curve;
#endif

    bool premultiplied() const
    {
#ifdef Q_OS_WIN
        return mask == QWindowsTextMask::Default;
#else
        return true;
#endif
    }

    bool operator==(const OutlineInk &other) const
    {
#ifdef Q_OS_WIN
        if (mask != other.mask)
            return false;
#endif
        return color == other.color;
    }
};

struct GlyphStamp
{
    quint64 id;
    QRect rect;
};

struct OutlineMask
{
    QByteArray layout;
    QVector<GlyphStamp> glyphs;
    OutlineInk ink;
    QRectF shape;
    QRect rect;
    QImage image;
};

static constexpr int outlineEntryLimit = 2 * 1024 * 1024;

static QByteArray outlineMaskKey(const QPointF &pos, const QTextItemInt &item,
                                 const QTransform &matrix, const QPen &pen, quint64 fontId, QByteArray &slot)
{
    const QGlyphLayout &g = item.glyphs;
    if (!g.numGlyphs || g.numGlyphs > outlineEntryLimit / QGlyphLayout::SpaceNeeded)
        return {};

    // Keep the last layout at each run origin to reuse unchanged pixels across edits.
    const qreal header[] = { pos.x(), pos.y(), qreal(int(item.flags)),
                             matrix.m11(), matrix.m22(), matrix.dx(), matrix.dy(),
                             pen.widthF(), pen.miterLimit(), qreal(pen.joinStyle()), qreal(pen.capStyle()) };
    slot.reserve(sizeof(header) + sizeof(fontId) + 8);
    slot.append(reinterpret_cast<const char *>(&fontId), sizeof(fontId));
    slot.append(reinterpret_cast<const char *>(header), sizeof(header));
    QByteArray key;
    key.reserve(sizeof(item.width) + g.numGlyphs * QGlyphLayout::SpaceNeeded);
    key.append(reinterpret_cast<const char *>(&item.width), sizeof(item.width));
    const auto append = [&](const auto *data) {
        key.append(reinterpret_cast<const char *>(data), g.numGlyphs * sizeof(*data));
    };
    append(g.glyphs);
    append(g.advances);
    append(g.offsets);
    append(g.justifications);
    append(g.attributes);
    return key;
}

struct GlyphAreas
{
    quint64 id;
    QRect rect;
    QVector<uint> samples;
    QRectF shape;
};

// Font engines can be evicted by QFontCache between frames. Thread-local
// masks keyed by a retired engine id can never be hit again. Reclaim those
// entries on the painting thread, without retaining the engine or touching
// another thread's cache from a font engine destructor.
struct OutlineCaches
{
    QCache<QByteArray, GlyphAreas> areas{12 * 1024 * 1024};
    QCache<QByteArray, OutlineMask> masks{16 * 1024 * 1024};
    QHash<quint64, QWeakPointer<quint64>> fonts;

    template<class T> void prune(QCache<QByteArray, T> &cache)
    {
        const auto keys = cache.keys();
        for (const auto &key : keys) {
            quint64 id;
            memcpy(&id, key.constData(), sizeof(id));
            if (!fonts.contains(id))
                cache.remove(key);
        }
    }

    void track(const QSharedPointer<quint64> &id)
    {
        if (fonts.contains(*id))
            return;
        bool removed = false;
        for (auto it = fonts.begin(); it != fonts.end();) {
            if (it.value().isNull()) {
                it = fonts.erase(it);
                removed = true;
            } else {
                ++it;
            }
        }
        if (removed) {
            prune(areas);
            prune(masks);
        }
        fonts.insert(*id, id.toWeakRef());
    }
};

static OutlineCaches &outlineCaches()
{
    static thread_local OutlineCaches caches;
    return caches;
}

static quint64 outlineFontId(QFontEngine *engine)
{
    static char context;
    auto *font = static_cast<OutlineFontId *>(engine->glyphCache(
            &context, QFontEngine::Format_A8, QTransform()));
    if (!font) {
        font = new OutlineFontId;
        engine->setGlyphCache(&context, font);
    }
    outlineCaches().track(font->id);
    return *font->id;
}

static void addGlyphAreas(const GlyphAreas &glyph, QPoint offset, uint *sum, const QSize &size)
{
    const QRect bounds = glyph.rect.translated(offset);
    const QRect slice = bounds.intersected(QRect(QPoint(), size));
    if (slice.isEmpty())
        return;
    for (int y = slice.top(); y <= slice.bottom(); ++y) {
        const uint *src = glyph.samples.constData() + (y - bounds.y()) * bounds.width() + (slice.x() - bounds.x());
        uint *dst = sum + y * size.width() + slice.x();
        int x = 0;
#if defined(__SSE2__)
        for (; x + 4 <= slice.width(); x += 4) {
            const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + x));
            const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(dst + x));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + x), _mm_add_epi32(a, b));
        }
#endif
        for (; x < slice.width(); ++x)
            dst[x] += src[x];
    }
}

static QVector<uint> rasterizeGlyphAreas(QT_FT_Outline *outline, const QRect &bounds)
{
    const int w = bounds.width(), h = bounds.height();
    if (!outline || !outline->n_points || outline->n_points > 8192 || bounds.isEmpty()
            || qint64(w + 1) * h > QT_GRAY_GLYPH_MAX_CELLS)
        return {};
    for (int j = 0; j < outline->n_points; ++j) {
        outline->points[j].x -= bounds.x() * 64;
        outline->points[j].y -= bounds.y() * 64;
    }
    QVector<uint> samples(w * h);
    if (!qt_gray_glyph_areas(outline, samples.data(), w, h))
        return {};
    return samples;
}

struct OutlineRun
{
    QVector<GlyphStamp> glyphs;
    QVector<GlyphAreas> areas;
    QRectF shape;
    QRect ink;
};

// Bound the distance to the chord in device pixels with Wang's formula.
// The generic flattener measures the length of short curves, which can
// subdivide a tiny round join hundreds of times at LCD sample density.
static void roundGlyphCubic(qfixed c1x, qfixed c1y, qfixed c2x, qfixed c2y,
                            qfixed ex, qfixed ey, void *data)
{
    auto *mapper = static_cast<QOutlineMapper *>(data);
    const QPointF a = mapper->m_elements.last();
    const QPointF b(qt_fixed_to_real(c1x), qt_fixed_to_real(c1y));
    const QPointF c(qt_fixed_to_real(c2x), qt_fixed_to_real(c2y));
    const QPointF d(qt_fixed_to_real(ex), qt_fixed_to_real(ey));
    const auto lengthSquared = [mapper](QPointF v) {
        // The extra four horizontal samples share one device pixel.
        const qreal x = v.x() * (mapper->m_transform.m11() * 0.25);
        const qreal y = v.y() * mapper->m_transform.m22();
        return x * x + y * y;
    };
    const qreal m = qMax(lengthSquared(a - 2 * b + c), lengthSquared(b - 2 * c + d));
    constexpr qreal precision = 32; // Target 1/32 pixel maximum chord error.
    const int segments = qCeil(qMin(qreal(512), qSqrt(0.75 * precision * qSqrt(m))));
    for (int i = 1; i < segments; ++i) {
        const qreal t = qreal(i) / segments;
        const qreal u = 1 - t;
        mapper->lineTo((u * u * u) * a + (3 * u * u * t) * b + (3 * u * t * t) * c + (t * t * t) * d);
    }
    mapper->lineTo(d);
}

struct OutlineGlyphJob
{
    QByteArray key;
    QPainterPath path;
    QTransform transform;
    QPointF logical;
    QPoint offset;
    GlyphAreas areas;
};

static void rasterizeOutlineBatch(OutlineGlyphJob *jobs, int count, const QPen &pen)
{
    QAtomicInt next(0);
    const auto render = [&, pen] {
        const bool round = pen.joinStyle() == Qt::RoundJoin;
        QStroker stroker;
        stroker.setStrokeWidth(pen.widthF());
        if (round)
            stroker.setRoundGlyphJoin();
        else
            stroker.setJoinStyle(pen.joinStyle());
        stroker.setCapStyle(pen.capStyle());
        stroker.setMiterLimit(pen.miterLimit());
        stroker.setMoveToHook(qt_ft_outline_move_to);
        stroker.setLineToHook(qt_ft_outline_line_to);
        stroker.setCubicToHook(round ? roundGlyphCubic : qt_ft_outline_cubic_to);
        QOutlineMapper mapper;
        mapper.m_clip_rect = QRect(-QT_RASTER_COORD_LIMIT, -QT_RASTER_COORD_LIMIT,
                                   QT_RASTER_COORD_LIMIT * 2, QT_RASTER_COORD_LIMIT * 2);
        for (;;) {
            const int i = next.fetchAndAddRelaxed(1);
            if (i >= count)
                break;
            auto &job = jobs[i];
            mapper.setMatrix(job.transform);
            mapper.beginOutline(Qt::WindingFill);
            stroker.strokePath(job.path, &mapper, QTransform());
            mapper.endOutline();
            job.areas.rect = mapper.controlPointRect.toAlignedRect();
            job.areas.samples = rasterizeGlyphAreas(mapper.outline(), job.areas.rect);
        }
    };
    runRasterBatch(count, render);
}

// Resolve the face on the painting thread. Workers only consume paths.
// Bitmap strikes and color fonts keep the native renderer.
static bool supportsOutlineCache(const QFontEngine *face)
{
    return face && (face->type() == QFontEngine::Mac
            || (face->type() == QFontEngine::Freetype && face->isSmoothlyScalable
                && face->glyphFormat != QFontEngine::Format_ARGB));
}

static bool prepareOutlineGlyphs(OutlineRun &run, const QTransform &matrix, const QPen &pen,
                                 const QPointF &pos, const QTextItemInt &item, quint64 fontId)
{
    const auto &g = item.glyphs;
    const bool round = pen.joinStyle() == Qt::RoundJoin;
    if (item.flags || (!round && g.numGlyphs < 4) || g.numGlyphs > 2048
            || qAbs(matrix.dx()) > 1e8 || qAbs(matrix.dy()) > 1e8
            || pen.widthF() * qMin(matrix.m11(), matrix.m22()) <= 1)
        return false;
    QFontEngine *engine = item.fontEngine;
    auto *multi = engine->type() == QFontEngine::Multi ? static_cast<QFontEngineMulti *>(engine) : nullptr;
    if (multi)
        engine = multi->engine(0);
#ifdef Q_OS_WIN
    if (engine->type() == QFontEngine::DirectWrite) {
        // Preserve whole-run fallback when DirectWrite mixes font faces.
        if (multi) {
            for (int i = 0; i < g.numGlyphs; ++i) {
                if (QFontEngineMulti::highByte(g.glyphs[i]))
                    return false;
            }
            multi = nullptr;
        }
    } else
#endif
    if (!supportsOutlineCache(engine)) {
        return false;
    }
    if (multi)
        engine = multi;

    QVarLengthArray<QFixedPoint> positions;
    QVarLengthArray<glyph_t> glyphs;
    engine->getGlyphPositions(g, QTransform::fromTranslate(pos.x(), pos.y()), item.flags, glyphs, positions);
    auto &cache = outlineCaches().areas;
    const qreal header[] = { matrix.m11(), matrix.m22(), pen.widthF(), pen.miterLimit(),
                             qreal(pen.joinStyle()), qreal(pen.capStyle()) };
    QByteArray key;
    key.reserve(sizeof(header) + sizeof(fontId) + 3 * sizeof(qreal));
    key.append(reinterpret_cast<const char *>(&fontId), sizeof(fontId));
    key.append(reinterpret_cast<const char *>(header), sizeof(header));
    const int prefix = key.size();
    run.glyphs.reserve(glyphs.size());
    run.areas.reserve(glyphs.size());
    int total = 0;
    const auto append = [&](const GlyphAreas *areas, QPointF logical, QPoint offset) {
        total += areas->samples.size();
        if (total > 4 * 1024 * 1024)
            return false;
        run.shape |= areas->shape.translated(logical);
        const QRect rect = areas->rect.translated(offset);
        run.ink |= rect;
        run.glyphs.append({areas->id, rect});
        run.areas.append(*areas);
        run.areas.last().rect = rect;
        return true;
    };

    // Read font faces and update the thread-local caches on the painting
    // thread only. Cap both the number of outstanding paths and scratch space.
    constexpr int batchSize = 16;
    QVarLengthArray<OutlineGlyphJob, batchSize> pending;
    const auto flush = [&] {
        rasterizeOutlineBatch(pending.data(), pending.size(), pen);
        for (auto &job : pending) {
            if (job.areas.samples.isEmpty())
                return false;
            // A serial survives eviction and reuse of the same cache address.
            static thread_local quint64 nextId = 0;
            job.areas.id = ++nextId;
            job.areas.shape = job.path.controlPointRect();
            const int cost = job.key.size() + job.areas.samples.size() * sizeof(uint) + 192;
            if (!append(&job.areas, job.logical, job.offset)
                    || !cache.insert(job.key, new GlyphAreas(job.areas), cost))
                return false;
        }
        pending.clear();
        return true;
    };
    for (int i = 0; i < glyphs.size(); ++i) {
        // Like SkPackedGlyphID, separate device translation from sample phase.
        const QPointF logical = positions[i].toPointF();
        const QPointF at = matrix.map(logical);
        if (!qIsFinite(at.x()) || !qIsFinite(at.y()) || qAbs(at.x()) > 1e7 || qAbs(at.y()) > 1e7)
            return false;
        const QPoint offset(qFloor(at.x()), qFloor(at.y()));
        const qreal placement[] = { qreal(glyphs[i]), at.x() - offset.x(), at.y() - offset.y() };
        key.truncate(prefix);
        key.append(reinterpret_cast<const char *>(placement), sizeof(placement));
        // Publish preceding misses in order before looking up a repeated
        // glyph. Inserting the batch can evict other entries from the cache.
        if (!pending.isEmpty() && (pending.size() == batchSize || cache.contains(key)
                || std::any_of(pending.cbegin(), pending.cend(),
                               [&](const OutlineGlyphJob &job) { return job.key == key; }))) {
            if (!flush())
                return false;
        }
        if (auto *areas = cache.object(key)) {
            if (!append(areas, logical, offset))
                return false;
            continue;
        }
        QPainterPath glyph;
        QFixedPoint zero;
        glyph_t index = glyphs[i];
        QFontEngine *face = engine;
        // Keep the fallback slot in the cache key. Each face expects only
        // the glyph index from that face, without Qt's high byte.
        if (multi) {
            face = multi->engine(QFontEngineMulti::highByte(index));
            if (!supportsOutlineCache(face))
                return false;
            index &= 0x00ffffff;
        }
        face->addGlyphsToPath(&index, &zero, 1, &glyph, item.flags);
        if (glyph.isEmpty())
            continue;
        const QTransform transform(matrix.m11(), 0, 0, matrix.m22(), placement[1], placement[2]);
        pending.append({key, glyph, transform, logical, offset, {}});
    }
    if (!pending.isEmpty() && !flush())
        return false;
    return !run.ink.isEmpty();
}

static void filterOutlineRow(QRgb *row, const uchar *src, int width, const OutlineInk &ink)
{
    // As in Skia src/core/SkScalerContext.cpp, sample a Gaussian (sigma 5/3)
    // over three pixels. Each channel sums to at most 272 * 255, so the
    // three 20-bit accumulators can share a multiply without carrying.
    const auto filtered = [](const uchar *p) {
        constexpr quint64 r = 1, g = r << 20, b = r << 40;
        constexpr quint64 weights[] = {
            3*r, 11*r + 2*g, 28*r + 8*g + b, 51*r + 22*g + 5*b,
            64*r + 43*g + 16*b, 57*r + 61*g + 36*b, 36*r + 61*g + 57*b, 16*r + 43*g + 64*b,
            5*r + 22*g + 51*b, r + 8*g + 28*b, 2*g + 11*b, 3*b
        };
        quint64 sum = 0;
        for (int i = 0; i < 12; ++i)
            sum += p[i] * weights[i];
        return qRgb(qMin(255, int(sum >> 8) & 511), qMin(255, int(sum >> 28) & 511),
                    qMin(255, int(sum >> 48)));
    };
#ifdef Q_OS_WIN
    if (ink.mask != QWindowsTextMask::Default) {
        const auto mask = ink.mask;
        for (int x = 0; x < width; ++x, src += 4)
            row[x] = filtered(src);
        if (mask == QWindowsTextMask::GrayOutline) {
            for (int x = 0; x < width; ++x) {
                const QRgb pixel = row[x];
                const int gray = (qRed(pixel) + qGreen(pixel) + qBlue(pixel)) / 3;
                row[x] = ink.curve[gray] * 0x01010101u;
            }
        } else if (mask == QWindowsTextMask::Rgb || mask == QWindowsTextMask::Bgr) {
            qt_prepareLcdMask(row, row, width, ink.color, mask, ink.curve);
        }
        return;
    }
#endif
    // Use the same coverage for all channels, including on transparent layers.
    // Cache premultiplied pixels so the normal SourceOver blitter can reuse them.
    for (int x = 0; x < width; ++x, src += 4) {
        const QRgb pixel = filtered(src);
        const int gray = (qRed(pixel) + qGreen(pixel) + qBlue(pixel)) / 3;
        row[x] = BYTE_MUL(ink.color, gray);
    }
}

// A Gaussian tap spans the adjacent pixel on each side. Keep coordinates
// in four horizontal samples until the final expansion to device pixels.
static QRect outlinePixels(const QRect &samples)
{
    const int left = qFloor(samples.x() * 0.25) - 1;
    const int end = qCeil((samples.right() + 1) * 0.25) + 1;
    return QRect(left, samples.y(), end - left, samples.height());
}

static QImage renderOutlineRun(const OutlineRun &run, OutlineMask *previous, bool replacing,
                               const OutlineInk &ink)
{
    const QRect rect = outlinePixels(run.ink);
    QRect patch = rect;
    QImage image;
    if (previous && previous->ink == ink && !previous->glyphs.isEmpty()) {
        // Reuse a neighbouring line too, but only when the phase and the
        // translation of each shared glyph agree to a whole device pixel.
        const auto &old = previous->glyphs;
        QPoint shift;
        for (int i = 0; i < qMin(old.size(), run.glyphs.size()); ++i) {
            if (old[i].id == run.glyphs[i].id) {
                shift = run.glyphs[i].rect.topLeft() - old[i].rect.topLeft();
                shift.rx() -= shift.x() % 4;
                break;
            }
        }
        QRect changed;
        for (int i = 0; i < qMax(old.size(), run.glyphs.size()); ++i) {
            if (i < old.size() && i < run.glyphs.size()) {
                const auto &a = old[i];
                const auto &b = run.glyphs[i];
                if (a.id == b.id && a.rect.translated(shift) == b.rect)
                    continue;
            }
            if (i < old.size())
                changed |= old[i].rect.translated(shift);
            if (i < run.glyphs.size())
                changed |= run.glyphs[i].rect;
        }
        patch = changed.isEmpty() ? QRect() : rect.intersected(outlinePixels(changed));
        if (patch != rect) {
            const QPoint base = previous->image.offset() + QPoint(shift.x() / 4, shift.y());
            if (replacing && rect.topLeft() == base && rect.size() == previous->image.size())
                image.swap(previous->image);
            else
                image = previous->image.copy(rect.translated(-base));
        }
    }
    if (image.isNull()) {
        patch = rect;
        image = QImage(rect.size(), ink.premultiplied() ? QImage::Format_ARGB32_Premultiplied
                                                        : QImage::Format_ARGB32);
        if (image.isNull())
            return {};
    }
    image.setOffset(rect.topLeft());
    if (patch.isEmpty())
        return image;

    // Sum winding areas of all overlapping neighbours before clamping.
    const int width = (patch.width() + 2) * 4;
    const QPoint offset((1 - patch.x()) * 4, -patch.y());
    // Reuse the scratch storage across lines. The entry limit caps this
    // at 8 MiB even for an entire run of overlapping glyphs.
    static thread_local QVector<uint> sum;
    sum.fill(0, width * patch.height());
    for (const auto &glyph : run.areas)
        addGlyphAreas(glyph, offset, sum.data(), QSize(width, patch.height()));
    QVarLengthArray<uchar, 512> row(width);
    for (int y = 0; y < patch.height(); ++y) {
        qt_gray_areas_to_alpha(sum.constData() + y * width, row.data(), width);
        auto *dst = reinterpret_cast<QRgb *>(image.scanLine(y + patch.y() - rect.y()));
        filterOutlineRow(dst + (patch.x() - rect.x()), row.data(), patch.width(), ink);
    }
    return image;
}

// Sample the stroked path in device space. The LCD filter needs one neighbour
// on either side even when a repaint clips the run in the middle of a glyph.
bool QRasterPaintEngine::drawTextOutline(const QPointF &pos, const QTextItemInt &item, bool noSubpixel)
{
    ensurePen();
    ensureRasterState();
    auto *s = state();
    auto *buffer = rasterBuffer();
    const auto *clip = clipData();
    if (!s->flags.fast_text || (clip && !clip->hasRectClip)
            || s->pen.style() != Qt::SolidLine || s->pen.isCosmetic()
            || s->matrix.type() > QTransform::TxScale || s->matrix.m11() <= 0 || s->matrix.m22() <= 0
            || (buffer->format != QImage::Format_RGB32 && buffer->format != QImage::Format_ARGB32_Premultiplied))
        return false;

    if (s->pen.joinStyle() != Qt::SvgMiterJoin && s->pen.joinStyle() != Qt::RoundJoin)
        return false;
#ifndef Q_OS_WIN
    Q_UNUSED(noSubpixel);
    const OutlineInk ink{s->penData.solidColor.toArgb32()};
    const uint transfer[] = { ink.color };
#else
    static const auto preferred = windowsTextMask();
    auto *face = item.fontEngine;
    if (face->type() == QFontEngine::Multi)
        face = static_cast<QFontEngineMulti *>(face)->engine(0);
    const bool grayscale = face->type() == QFontEngine::Freetype;
    if (!grayscale && (preferred == QWindowsTextMask::Default || !s->penData.alphaRGBBlit))
        return false;
    auto mask = grayscale ? QWindowsTextMask::Default : noSubpixel ? QWindowsTextMask::Neutral : preferred;
    // Match Skia's 48 px LCD cutoff on large round outlines. The effective
    // em area accounts for the canvas zoom and the annotation scale.
    const qreal em = item.fontEngine->fontDef.pixelSize;
    if (!grayscale && s->pen.joinStyle() == Qt::RoundJoin && buffer->textOutlineCoverage
            && em * em * s->matrix.m11() * s->matrix.m22() > 48 * 48)
        mask = QWindowsTextMask::GrayOutline;
    QScopedValueRollback<QWindowsTextMask> scope(currentMask, mask);
    const OutlineInk ink{s->penData.solidColor.toArgb32(), mask, buffer->textOutlineCoverage};
    const bool preblended = mask != QWindowsTextMask::Neutral;
    const uint transfer[] = { uint(mask), preblended ? ink.color : 0u };
#endif
    const auto blend = qBlendFunctions[buffer->format][QImage::Format_ARGB32_Premultiplied];
    if (ink.premultiplied() && !blend)
        return false;
    auto &cache = outlineCaches().masks;
    // Integer device translations move a mask without changing its samples.
    const QPoint origin = qAbs(s->matrix.dx()) < 1e8 && qAbs(s->matrix.dy()) < 1e8
            ? QPoint(qFloor(s->matrix.dx()), qFloor(s->matrix.dy())) : QPoint();
    const QTransform local = s->matrix * QTransform::fromTranslate(-origin.x(), -origin.y());
    const quint64 fontId = outlineFontId(item.fontEngine);
    QByteArray slot;
    QByteArray key = outlineMaskKey(pos, item, local, s->pen, fontId, slot);
    if (!key.isEmpty())
        slot.append(reinterpret_cast<const char *>(transfer), sizeof(transfer));
    static thread_local QByteArray lastSlot;
    auto *previous = key.isEmpty() ? nullptr : cache.object(slot);
    const auto *cached = previous && previous->layout == key ? previous : nullptr;
    OutlineRun run;
    bool prepared = false;
#ifdef Q_OS_WIN
    QPainterPath path;
#endif
    QRectF shape;
    if (cached) {
        shape = cached->shape.translated(origin);
    } else {
        prepared = !key.isEmpty() && prepareOutlineGlyphs(run, local * QTransform::fromScale(4, 1),
                                                         s->pen, pos, item, fontId);
        QRectF control = run.shape;
        if (!prepared) {
            if (ink.premultiplied())
                return false;
#ifdef Q_OS_WIN
            path = qt_textItemOutline(pos, item);
            control = path.controlPointRect();
#endif
        }
        const qreal limit = s->pen.joinStyle() == Qt::RoundJoin ? 1 : qMax(qreal(1), s->pen.miterLimit());
        const qreal pad = s->pen.widthF() * limit * 0.5;
        shape = s->matrix.mapRect(control.adjusted(-pad, -pad, pad, pad))
                .adjusted(-1, -1, 1, 1);
    }
    QRectF bounds = shape.intersected(QRectF(0, 0, buffer->width(), buffer->height()));
    if (clip)
        bounds &= clip->clipRect;
    if (bounds.isEmpty())
        return true;
    const QRect rect = bounds.toAlignedRect();
    constexpr int samples = 4;
    if (rect.width() > 32767 / samples - 2 || rect.height() > 32767)
        return false;

    const auto blit = [&](const QImage &image, QPoint topLeft) {
        const QRect slice = rect.intersected(QRect(topLeft, image.size()));
        if (slice.isEmpty())
            return;
        const QPoint offset = slice.topLeft() - topLeft;
        const uchar *src = image.constScanLine(offset.y()) + offset.x() * 4;
        if (ink.premultiplied()) {
            blend(buffer->scanLine(slice.y()) + slice.x() * 4, buffer->bytesPerLine(), src,
                  image.bytesPerLine(), slice.width(), slice.height(), 256);
            return;
        }
#ifdef Q_OS_WIN
        if (preblended) {
            blitLcdMask(buffer, image, slice, topLeft, ink.color);
            return;
        }
        alphaPenBlt(src, image.bytesPerLine(), 32, slice.x(), slice.y(), slice.width(), slice.height(), true);
#endif
    };
    // A caret repaint can consume a slice of an existing mask. Never use a
    // partially generated mask outside its original coverage.
    if (cached && cached->rect.translated(origin).contains(rect)) {
        blit(cached->image, cached->image.offset() + origin);
        return true;
    }
    if (qint64(rect.width()) * rect.height() * 4 + key.size() + 384 > outlineEntryLimit)
        key.clear();
    // Glyphs are rasterized unclipped. Cache the complete run even on a
    // narrow repaint, so the first tile and later full draws match exactly.
    if (prepared && !key.isEmpty() && run.ink.width() < QT_RASTER_COORD_LIMIT
            && qint64(run.ink.width() + 24) * run.ink.height() + key.size() + 384
                + run.glyphs.capacity() * int(sizeof(GlyphStamp)) < outlineEntryLimit) {
        const bool replacing = previous != nullptr;
        if (!previous && !lastSlot.isEmpty())
            previous = cache.object(lastSlot);
        QImage image = renderOutlineRun(run, previous, replacing, ink);
        if (!image.isNull()) {
            blit(image, image.offset() + origin);
            const int cost = int(image.sizeInBytes()) + key.size() + 384
                    + run.glyphs.capacity() * sizeof(GlyphStamp);
            lastSlot = slot;
            cache.insert(slot, new OutlineMask{key, run.glyphs, ink, shape.translated(-origin),
                                               shape.translated(-origin).toAlignedRect(), image}, cost);
            return true;
        }
    }
#ifndef Q_OS_WIN
    // Preserve the native path for runs that cannot use the glyph cache.
    return false;
#else
    if (ink.premultiplied())
        return false;
    if (cached || prepared)
        path = qt_textItemOutline(pos, item);
    const QTransform matrix = s->matrix * QTransform::fromTranslate(1 - rect.x(), -rect.y())
            * QTransform::fromScale(samples, 1);

    QImage coverage((rect.width() + 2) * samples, rect.height(), QImage::Format_Alpha8);
    if (coverage.isNull())
        return false;
    {
        coverage.fill(0);
        QPainter maskPainter(&coverage);
        static_cast<QRasterPaintEngine *>(maskPainter.paintEngine())->rasterBuffer()->textOutlineMask = true;
        maskPainter.setRenderHint(QPainter::Antialiasing);
        maskPainter.setTransform(matrix);
        QPen pen = s->pen;
        pen.setColor(Qt::white);
        maskPainter.strokePath(path, pen);
        maskPainter.end();
    }

    // The control bounds are conservative. Skip transparent rows above
    // and below the actual stroke for filtering, caching and compositing.
    const auto emptyRow = [&](int y) {
        const uchar *row = coverage.constScanLine(y);
        return !row[0] && !memcmp(row, row + 1, coverage.width() - 1);
    };
    int top = 0, bottom = rect.height();
    while (top < bottom && emptyRow(top))
        ++top;
    if (top == bottom)
        return true;
    while (emptyRow(bottom - 1))
        --bottom;

    // Stream oversized runs without allocating a second full-size bitmap.
    QImage image(rect.width(), key.isEmpty() ? 1 : bottom - top, QImage::Format_ARGB32);
    if (image.isNull())
        return false;
    for (int y = top; y < bottom; ++y) {
        const uchar *src = coverage.constScanLine(y);
        QRgb *row = reinterpret_cast<QRgb *>(image.scanLine(key.isEmpty() ? 0 : y - top));
        filterOutlineRow(row, src, rect.width(), ink);
        if (key.isEmpty())
            blit(image, rect.topLeft() + QPoint(0, y));
    }
    if (!key.isEmpty()) {
        const QPoint start = rect.topLeft() + QPoint(0, top);
        blit(image, start);
        image.setOffset(start - origin);
        cache.insert(slot, new OutlineMask{key, {}, ink, shape.translated(-origin),
                                           rect.translated(-origin), image},
                     int(image.sizeInBytes()) + key.size() + 384);
    }
    return true;
#endif
}

#ifdef Q_OS_WIN
extern "C" Q_GUI_EXPORT bool qt_pixpin_fillingLightInkCache()
{
    return currentInkCache == &lightInkCache;
}

extern "C" Q_GUI_EXPORT bool qt_pixpin_fillingDarkInkCache()
{
    return currentInkCache == &darkInkCache;
}
#endif

#ifdef Q_OS_MACOS
namespace {
// CoreText quantizes subpixel positions differently at each device scale.
struct RasterGlyphAtlas : QImageTextureGlyphCache
{
    using QImageTextureGlyphCache::QImageTextureGlyphCache;
    int phaseCount = 0;

    void beginFillTexture() override
    {
        if (m_pendingGlyphs.size() < 128 || m_format != QFontEngine::Format_A8
                || m_current_fontengine->type() != QFontEngine::Mac || m_transform.type() > QTransform::TxScale)
            return;
        const auto *batch = static_cast<const QMacGlyphBatch *>(
                m_current_fontengine->userData().toMap().value(QMacGlyphBatch::key()).value<void *>());
        if (!batch)
            return;

        struct Job {
            GlyphAndSubPixelPosition key;
            Coord coord;
            QImage mask;
        };
        // Bound temporary mask storage even for an entire document's worth of glyphs.
        const int capacity = qMin(m_pendingGlyphs.size(), 512);
        QVector<Job> jobs;
        jobs.reserve(capacity);
        const bool dark = qt_mac_applicationIsInDarkMode();
        auto it = m_pendingGlyphs.cbegin();
        while (it != m_pendingGlyphs.cend()) {
            jobs.clear();
            while (jobs.size() < capacity && it != m_pendingGlyphs.cend()) {
                jobs.append({it.key(), it.value(), {}});
                ++it;
            }

            const int count = jobs.size();
            auto *data = jobs.data();
            QAtomicInt next(0);
            runRasterBatch(count, [&] {
                QMacGlyphBatch::Worker worker{{}, dark};
                for (;;) {
                    const int first = next.fetchAndAddRelaxed(8);
                    if (first >= count)
                        break;
                    for (int i = first; i < qMin(first + 8, count); ++i) {
                        auto &job = data[i];
                        job.mask = batch->render(m_current_fontengine, job.key.glyph,
                                                 job.key.subPixelPosition, m_transform, worker);
                    }
                }
            }, 2);
            // Only the drawing thread writes to the atlas.
            for (auto &job : jobs)
                storeGlyph(job.coord, std::move(job.mask));
        }
        m_pendingGlyphs.clear();
    }
};

// Bound large and rotated masks separately from the regular, growing glyph atlas.
// QFontEngine retains at most four linear transforms per context.
struct CoreTextMasks : QFontEngineGlyphCache
{
    explicit CoreTextMasks(const QTransform &matrix)
        : QFontEngineGlyphCache(QFontEngine::Format_A8, matrix), rasterizer(matrix) {}

    QMacGlyphRasterizer rasterizer;
    QCache<quint64, QImage> masks{2 * 1024 * 1024};
};

bool useCoreTextMasks(QFontEngine *engine, const QTransform &m)
{
    if (engine->type() != QFontEngine::Mac || engine->glyphFormat != QFontEngine::Format_A8
            || m.type() > QTransform::TxRotate || !qFuzzyCompare(m.m11(), m.m22())
            || !qFuzzyCompare(m.m12(), -m.m21()) || !m.isInvertible())
        return false;
    const qreal size = engine->fontDef.pixelSize;
    const qreal area = size * size * m.determinant();
    if (m.type() != QTransform::TxRotate && (area <= 64 * 64 || m.m11() <= 0))
        return false;
    static const bool useDefaultLimit = !qEnvironmentVariableIsSet("QT_MAX_CACHED_GLYPH_SIZE");
    return useDefaultLimit && area > 0 && area <= 192 * 192 && !engine->synthesized()
            && (engine->fontDef.stretch == 0 || engine->fontDef.stretch == 100)
            && !(engine->fontDef.styleStrategy & QFont::NoAntialias) && engine->handle();
}
}
#endif

/*!
    \internal
*/
bool QRasterPaintEngine::drawCachedGlyphs(int numGlyphs, const glyph_t *glyphs,
                                          const QFixedPoint *positions, QFontEngine *fontEngine)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

#ifdef Q_OS_MACOS
    if (useCoreTextMasks(fontEngine, s->matrix)) {
        static const char coreTextContext = 0;
        auto *cache = static_cast<CoreTextMasks *>(
                fontEngine->glyphCache(&coreTextContext, QFontEngine::Format_A8, s->matrix));
        if (!cache) {
            cache = new CoreTextMasks(s->matrix);
            fontEngine->setGlyphCache(&coreTextContext, cache);
        }
        const auto font = fontEngine->handle();
        const bool rotated = s->matrix.type() == QTransform::TxRotate;
        for (int i = 0; i < numGlyphs; ++i) {
            // Round to the nearest quarter pixel, including carry into the next pixel.
            const QFixed x = positions[i].x + QFixed::fromFixed(8);
            const QFixed y = positions[i].y + QFixed::fromFixed(rotated ? 8 : 32);
            const int phaseX = (x.value() & 63) >> 4;
            const int phaseY = rotated ? (y.value() & 63) >> 4 : 0;
            const quint64 key = (quint64(glyphs[i]) << 4) | (phaseY << 2) | phaseX;
            const QImage *mask = cache->masks.object(key);
            QImage generated;
            if (!mask) {
                generated = cache->rasterizer.mask(font, glyphs[i], QPointF(phaseX * 0.25, phaseY * 0.25));
                const auto cost = generated.sizeInBytes() + 128;
                if (cost <= cache->masks.maxCost())
                    cache->masks.insert(key, new QImage(generated), int(cost));
                mask = &generated;
            }
            if (!mask->isNull()) {
                const QPoint pos = QPoint(qFloor(x), qFloor(y)) + mask->offset();
                alphaPenBlt(mask->constBits(), mask->bytesPerLine(), 8, pos.x(), pos.y(),
                            mask->width(), mask->height(), false);
            }
        }
        return true;
    }
#endif

    if (fontEngine->hasInternalCaching()) {
        QFontEngine::GlyphFormat neededFormat =
            painter()->device()->devType() == QInternal::Widget
            ? QFontEngine::Format_None
            : QFontEngine::Format_A8;

        if (d_func()->mono_surface) // alphaPenBlt can handle mono, too
            neededFormat = QFontEngine::Format_Mono;

        for (int i = 0; i < numGlyphs; i++) {
            QFixed spp = fontEngine->subPixelPositionForX(positions[i].x);

            const QFontEngine::Glyph *alphaMap = fontEngine->glyphData(glyphs[i], spp, neededFormat, s->matrix);
            if (!alphaMap)
                continue;

            int depth;
            int bytesPerLine;
            switch (alphaMap->format) {
            case QFontEngine::Format_Mono:
                depth = 1;
                bytesPerLine = ((alphaMap->width + 31) & ~31) >> 3;
                break;
            case QFontEngine::Format_A8:
                depth = 8;
                bytesPerLine = (alphaMap->width + 3) & ~3;
                break;
            case QFontEngine::Format_A32:
                depth = 32;
                bytesPerLine = alphaMap->width * 4;
                break;
            default:
                Q_UNREACHABLE();
            };

            alphaPenBlt(alphaMap->data, bytesPerLine, depth,
                        qFloor(positions[i].x) + alphaMap->x,
                        qRound(positions[i].y) - alphaMap->y,
                        alphaMap->width, alphaMap->height,
                        fontEngine->expectsGammaCorrectedBlending());
        }

    } else {
        QFontEngine::GlyphFormat glyphFormat = fontEngine->glyphFormat != QFontEngine::Format_None ? fontEngine->glyphFormat : d->glyphCacheFormat;

        const void *cacheContext = nullptr;
#ifdef Q_OS_WIN
        QWindowsTextMask mask = QWindowsTextMask::Default;
        static const bool adaptiveText = qgetenv("PIXPIN_QT_FONT_HINTING") == "vertical"
                && qgetenv("PIXPIN_QT_FONT_GAMMA") == "auto"
                && qgetenv("PIXPIN_QT_FONT_EDGES") != "gray";
        if (adaptiveText && glyphFormat == QFontEngine::Format_A32
                && fontEngine->type() == QFontEngine::DirectWrite && s->flags.fast_text
                && s->penData.solidColor.isOpaque() && fontEngine->expectsGammaCorrectedBlending()
                && (d->rasterBuffer->format == QImage::Format_RGB32
                    || d->rasterBuffer->format == QImage::Format_ARGB32_Premultiplied)) {
            const QRgb pen = s->penData.solidColor.toArgb32();
            static const QWindowsTextMask preferred = windowsTextMask();
            const bool useMask = preferred != QWindowsTextMask::Default && s->penData.alphaRGBBlit;
            const bool lcd = useMask && !(fontEngine->fontDef.styleStrategy & QFont::NoSubpixelAntialias)
                    && s->matrix.type() <= QTransform::TxRotate && s->matrix.m11() > 0 && s->matrix.m22() > 0;
            auto *strike = lcd ? windowsGlyphCache(fontEngine, s->matrix) : nullptr;
            const bool raw = strike ? strike->raw
                    : useMask && fontEngine->userData().toMap().value(QStringLiteral("rawTextCoverage")).toBool();
            if (raw) {
                cacheContext = &rawInkCache;
                mask = lcd ? preferred : QWindowsTextMask::Neutral;
                const qreal size = fontEngine->fontDef.pixelSize;
                if (lcd && mask != QWindowsTextMask::Neutral && size * size * qAbs(s->matrix.determinant()) > 48 * 48)
                    mask = QWindowsTextMask::GrayOutline;
                const QClipData *clip = d->clip();
                if (strike && strike->positioned && (s->matrix.type() <= QTransform::TxScale || strike->subpixelY)
                        && mask != QWindowsTextMask::Neutral
                        && (!clip || clip->hasRectClip) && s->penData.blend) {
                    drawLcdGlyphs(d->rasterBuffer.data(), clip, fontEngine, s->matrix, pen, mask,
                                  glyphs, positions, numGlyphs, strike);
                    return true;
                }
            } else if (qMin(qMin(qRed(pen), qGreen(pen)), qBlue(pen)) >= 224)
                cacheContext = &lightInkCache;
            else if (qGray(pen) < 32 && qMax(qMax(qRed(pen), qGreen(pen)), qBlue(pen)) <= 48)
                cacheContext = &darkInkCache;
        }
#endif
#ifdef Q_OS_MACOS
        static const char atlasContext = 0;
        cacheContext = &atlasContext;
#else
        using RasterGlyphAtlas = QImageTextureGlyphCache;
#endif
        auto *cache = static_cast<RasterGlyphAtlas *>(
                fontEngine->glyphCache(cacheContext, glyphFormat, s->matrix, QColor(s->penData.solidColor)));
        if (!cache) {
            cache = new RasterGlyphAtlas(glyphFormat, s->matrix, QColor(s->penData.solidColor));
            fontEngine->setGlyphCache(cacheContext, cache);
        }

#ifdef Q_OS_MACOS
        // Both populate() and the lookup below consult the engine's phase count.
        // Keep it local to this transform without changing QFontEngine's ABI.
        QScopedValueRollback<int> restoreCount(fontEngine->m_subPixelPositionCount, cache->phaseCount);
#endif
        cache->populate(fontEngine, numGlyphs, glyphs, positions);
#ifdef Q_OS_MACOS
        cache->phaseCount = fontEngine->m_subPixelPositionCount;
#endif
        {
#ifdef Q_OS_WIN
            QScopedValueRollback<const void *> scope(currentInkCache, cacheContext);
#endif
            cache->fillInPendingGlyphs();
        }

#ifdef Q_OS_WIN
        QScopedValueRollback<QWindowsTextMask> maskScope(currentMask, mask);
#endif
        const QImage &image = cache->image();
        qsizetype bpl = image.bytesPerLine();

        int depth = image.depth();
        int rightShift = 0;
        int leftShift = 0;
        if (depth == 32)
            leftShift = 2; // multiply by 4
        else if (depth == 1)
            rightShift = 3; // divide by 8

        int margin = fontEngine->glyphMargin(glyphFormat);
        const uchar *bits = image.bits();
        for (int i=0; i<numGlyphs; ++i) {

            QFixed subPixelPosition = fontEngine->subPixelPositionForX(positions[i].x);
            QTextureGlyphCache::GlyphAndSubPixelPosition glyph(glyphs[i], subPixelPosition);
            const QTextureGlyphCache::Coord &c = cache->coords[glyph];
            if (c.isNull())
                continue;

            int x = qFloor(positions[i].x) + c.baseLineX - margin;
            int y = qRound(positions[i].y) - c.baseLineY - margin;

            // printf("drawing [%d %d %d %d] baseline [%d %d], glyph: %d, to: %d %d, pos: %d %d\n",
            //        c.x, c.y,
            //        c.w, c.h,
            //        c.baseLineX, c.baseLineY,
            //        glyphs[i],
            //        x, y,
            //        positions[i].x.toInt(), positions[i].y.toInt());

            const uchar *glyphBits = bits + ((c.x << leftShift) >> rightShift) + c.y * bpl;

            if (glyphFormat == QFontEngine::Format_ARGB) {
                // The current state transform has already been applied to the positions,
                // so we prevent drawImage() from re-applying the transform by clearing
                // the state for the duration of the call.
                QTransform originalTransform = s->matrix;
                s->matrix = QTransform();
                drawImage(QPoint(x, y), QImage(glyphBits, c.w, c.h, bpl, image.format()));
                s->matrix = originalTransform;
            } else {
                alphaPenBlt(glyphBits, bpl, depth, x, y, c.w, c.h, fontEngine->expectsGammaCorrectedBlending());
            }
        }
    }
    return true;
}


/*!
 * Returns \c true if the rectangle is completely within the current clip
 * state of the paint engine.
 */
bool QRasterPaintEnginePrivate::isUnclipped_normalized(const QRect &r) const
{
    const QClipData *cl = clip();
    if (!cl) {
        // inline contains() for performance (we know the rects are normalized)
        const QRect &r1 = deviceRect;
        return (r.left() >= r1.left() && r.right() <= r1.right()
                && r.top() >= r1.top() && r.bottom() <= r1.bottom());
    }


    if (cl->hasRectClip) {
        // currently all painting functions clips to deviceRect internally
        if (cl->clipRect == deviceRect)
            return true;

        // inline contains() for performance (we know the rects are normalized)
        const QRect &r1 = cl->clipRect;
        return (r.left() >= r1.left() && r.right() <= r1.right()
                && r.top() >= r1.top() && r.bottom() <= r1.bottom());
    } else {
        return qt_region_strictContains(cl->clipRegion, r);
    }
}

bool QRasterPaintEnginePrivate::isUnclipped(const QRect &rect,
                                            int penWidth) const
{
    Q_Q(const QRasterPaintEngine);
    const QRasterPaintEngineState *s = q->state();
    const QClipData *cl = clip();
    if (!cl) {
        QRect r = qrect_normalized(rect);
        // inline contains() for performance (we know the rects are normalized)
        const QRect &r1 = deviceRect;
        return (r.left() >= r1.left() && r.right() <= r1.right()
                && r.top() >= r1.top() && r.bottom() <= r1.bottom());
    }


    // currently all painting functions that call this function clip to deviceRect internally
    if (cl->hasRectClip && cl->clipRect == deviceRect)
        return true;

    if (s->flags.antialiased)
        ++penWidth;

    QRect r = qrect_normalized(rect);
    if (penWidth > 0) {
        r.setX(r.x() - penWidth);
        r.setY(r.y() - penWidth);
        r.setWidth(r.width() + 2 * penWidth);
        r.setHeight(r.height() + 2 * penWidth);
    }

    if (cl->hasRectClip) {
        // inline contains() for performance (we know the rects are normalized)
        const QRect &r1 = cl->clipRect;
        return (r.left() >= r1.left() && r.right() <= r1.right()
                && r.top() >= r1.top() && r.bottom() <= r1.bottom());
    } else {
        return qt_region_strictContains(cl->clipRegion, r);
    }
}

inline bool QRasterPaintEnginePrivate::isUnclipped(const QRectF &rect,
                                                   int penWidth) const
{
    const QRectF norm = rect.normalized();
    if (norm.left() < INT_MIN || norm.top() < INT_MIN
            || norm.right() > INT_MAX || norm.bottom() > INT_MAX
            || norm.width() > INT_MAX || norm.height() > INT_MAX)
        return false;
    return isUnclipped(norm.toAlignedRect(), penWidth);
}

inline ProcessSpans
QRasterPaintEnginePrivate::getBrushFunc(const QRect &rect,
                                        const QSpanData *data) const
{
    return isUnclipped(rect, 0) ? data->unclipped_blend : data->blend;
}

inline ProcessSpans
QRasterPaintEnginePrivate::getBrushFunc(const QRectF &rect,
                                        const QSpanData *data) const
{
    return isUnclipped(rect, 0) ? data->unclipped_blend : data->blend;
}

inline ProcessSpans
QRasterPaintEnginePrivate::getPenFunc(const QRectF &rect,
                                      const QSpanData *data) const
{
    Q_Q(const QRasterPaintEngine);
    const QRasterPaintEngineState *s = q->state();

    if (!s->flags.fast_pen && s->matrix.type() > QTransform::TxTranslate)
        return data->blend;
    const int penWidth = s->flags.fast_pen ? 1 : qCeil(s->lastPen.widthF());
    return isUnclipped(rect, penWidth) ? data->unclipped_blend : data->blend;
}

static QPair<int, int> visibleGlyphRange(const QRectF &clip, QFontEngine *fontEngine,
                                         glyph_t *glyphs, QFixedPoint *positions, int numGlyphs)
{
    QFixed clipLeft = QFixed::fromReal(clip.left() - 1);
    QFixed clipRight = QFixed::fromReal(clip.right() + 1);
    QFixed clipTop = QFixed::fromReal(clip.top() - 1);
    QFixed clipBottom = QFixed::fromReal(clip.bottom() + 1);

    int first = 0;
    while (first < numGlyphs) {
        glyph_metrics_t metrics = fontEngine->boundingBox(glyphs[first]);
        QFixed left = metrics.x + positions[first].x;
        QFixed top = metrics.y + positions[first].y;
        QFixed right = left + metrics.width;
        QFixed bottom = top + metrics.height;
        if (left < clipRight && right > clipLeft && top < clipBottom && bottom > clipTop)
            break;
        ++first;
    }
    int last = numGlyphs - 1;
    while (last > first) {
        glyph_metrics_t metrics = fontEngine->boundingBox(glyphs[last]);
        QFixed left = metrics.x + positions[last].x;
        QFixed top = metrics.y + positions[last].y;
        QFixed right = left + metrics.width;
        QFixed bottom = top + metrics.height;
        if (left < clipRight && right > clipLeft && top < clipBottom && bottom > clipTop)
            break;
        --last;
    }
    return QPair<int, int>(first, last + 1);
}

/*!
   \reimp
*/
void QRasterPaintEngine::drawStaticTextItem(QStaticTextItem *textItem)
{
    if (textItem->numGlyphs == 0)
        return;

    ensurePen();
    ensureRasterState();

    QTransform matrix = state()->matrix;

    QFontEngine *fontEngine = textItem->fontEngine();
    if (shouldDrawCachedGlyphs(fontEngine, matrix)) {
        drawCachedGlyphs(textItem->numGlyphs, textItem->glyphs, textItem->glyphPositions,
                         fontEngine);
    } else if (matrix.type() < QTransform::TxProject) {
        bool invertible;
        QTransform invMat = matrix.inverted(&invertible);
        if (!invertible)
            return;

        QPair<int, int> range = visibleGlyphRange(invMat.mapRect(clipBoundingRect()),
                                                  textItem->fontEngine(), textItem->glyphs,
                                                  textItem->glyphPositions, textItem->numGlyphs);
        QStaticTextItem copy = *textItem;
        copy.glyphs += range.first;
        copy.glyphPositions += range.first;
        copy.numGlyphs = range.second - range.first;
        QPaintEngineEx::drawStaticTextItem(&copy);
    } else {
        QPaintEngineEx::drawStaticTextItem(textItem);
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawTextItem(const QPointF &p, const QTextItem &textItem)
{
    const QTextItemInt &ti = static_cast<const QTextItemInt &>(textItem);

#ifdef QT_DEBUG_DRAW
    Q_D(QRasterPaintEngine);
    fprintf(stderr," - QRasterPaintEngine::drawTextItem(), (%.2f,%.2f), string=%s ct=%d\n",
           p.x(), p.y(), QString::fromRawData(ti.chars, ti.num_chars).toLatin1().data(),
           d->glyphCacheFormat);
#endif

    if (ti.glyphs.numGlyphs == 0)
        return;
    ensurePen();
    ensureRasterState();

    QRasterPaintEngineState *s = state();
    QTransform matrix = s->matrix;

    if (shouldDrawCachedGlyphs(ti.fontEngine, matrix)) {
        QVarLengthArray<QFixedPoint> positions;
        QVarLengthArray<glyph_t> glyphs;

        matrix.translate(p.x(), p.y());
        ti.fontEngine->getGlyphPositions(ti.glyphs, matrix, ti.flags, glyphs, positions);

        drawCachedGlyphs(glyphs.size(), glyphs.constData(), positions.constData(), ti.fontEngine);
    } else if (matrix.type() < QTransform::TxProject
               && ti.fontEngine->supportsTransformation(matrix)) {
        bool invertible;
        QTransform invMat = matrix.inverted(&invertible);
        if (!invertible)
            return;

        QVarLengthArray<QFixedPoint> positions;
        QVarLengthArray<glyph_t> glyphs;

        ti.fontEngine->getGlyphPositions(ti.glyphs, QTransform::fromTranslate(p.x(), p.y()),
                                         ti.flags, glyphs, positions);
        QPair<int, int> range = visibleGlyphRange(invMat.mapRect(clipBoundingRect()),
                                                  ti.fontEngine, glyphs.data(), positions.data(),
                                                  glyphs.size());

        if (range.first >= range.second)
            return;

        QStaticTextItem staticTextItem;
        staticTextItem.color = s->pen.color();
        staticTextItem.font = s->font;
        staticTextItem.setFontEngine(ti.fontEngine);
        staticTextItem.numGlyphs = range.second - range.first;
        staticTextItem.glyphs = glyphs.data() + range.first;
        staticTextItem.glyphPositions = positions.data() + range.first;
        QPaintEngineEx::drawStaticTextItem(&staticTextItem);
    } else {
        QPaintEngineEx::drawTextItem(p, ti);
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawPoints(const QPointF *points, int pointCount)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen();
    if (!s->penData.blend)
        return;

    if (!s->flags.fast_pen) {
        QPaintEngineEx::drawPoints(points, pointCount);
        return;
    }

    QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
    stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
    stroker.drawPoints(points, pointCount);
}


void QRasterPaintEngine::drawPoints(const QPoint *points, int pointCount)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen();
    if (!s->penData.blend)
        return;

    if (!s->flags.fast_pen) {
        QPaintEngineEx::drawPoints(points, pointCount);
        return;
    }

    QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
    stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
    stroker.drawPoints(points, pointCount);
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawLines(const QLine *lines, int lineCount)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawLines(QLine*)" << lineCount;
#endif
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen();
    if (!s->penData.blend)
        return;

    if (s->flags.fast_pen) {
        QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
        stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
        for (int i=0; i<lineCount; ++i) {
            const QLine &l = lines[i];
            stroker.drawLine(l.p1(), l.p2());
        }
    } else {
        QPaintEngineEx::drawLines(lines, lineCount);
    }
}

void QRasterPaintEnginePrivate::rasterizeLine_dashed(QLineF line,
                                                     qreal width,
                                                     int *dashIndex,
                                                     qreal *dashOffset,
                                                     bool *inDash)
{
    Q_Q(QRasterPaintEngine);
    QRasterPaintEngineState *s = q->state();

    const QPen &pen = s->lastPen;
    const bool squareCap = (pen.capStyle() == Qt::SquareCap);
    const QVector<qreal> pattern = pen.dashPattern();

    qreal patternLength = 0;
    for (int i = 0; i < pattern.size(); ++i)
        patternLength += pattern.at(i);

    if (patternLength <= 0)
        return;

    qreal length = line.length();
    Q_ASSERT(length > 0);
    if (length / (patternLength * width) > QDashStroker::repetitionLimit()) {
        rasterizer->rasterizeLine(line.p1(), line.p2(), width / length, squareCap);
        return;
    }

    while (length > 0) {
        const bool rasterize = *inDash;
        qreal dash = (pattern.at(*dashIndex) - *dashOffset) * width;
        QLineF l = line;

        if (dash >= length) {
            dash = line.length();  // Avoid accumulated precision error in 'length'
            *dashOffset += dash / width;
            length = 0;
        } else {
            *dashOffset = 0;
            *inDash = !(*inDash);
            if (++*dashIndex >= pattern.size())
                *dashIndex = 0;
            length -= dash;
            l.setLength(dash);
            line.setP1(l.p2());
        }

        if (rasterize && dash > 0)
            rasterizer->rasterizeLine(l.p1(), l.p2(), width / dash, squareCap);
    }
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawLines(const QLineF *lines, int lineCount)
{
#ifdef QT_DEBUG_DRAW
    qDebug() << " - QRasterPaintEngine::drawLines(QLineF *)" << lineCount;
#endif
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen();
    if (!s->penData.blend)
        return;
    // A geometric one-pixel stroke can cover two sample centres per
    // column on a diagonal. Cosmetic lines keep their single-pixel rule.
    if (s->flags.fast_pen && !s->flags.antialiased && !s->flags.legacy_rounding
        && !s->lastPen.isCosmetic() && s->lastPen.widthF() == 1 && s->lastPen.capStyle() == Qt::FlatCap
        && s->lastPen.style() == Qt::SolidLine && s->matrix.type() <= QTransform::TxTranslate) {
        for (int i = 0; i < lineCount; ++i) {
            const auto &l = lines[i];
            const qreal pts[] = { l.x1(), l.y1(), l.x2(), l.y2() };
            QVectorPath segment(pts, 2, nullptr, QVectorPath::LinesHint);
            QPaintEngineEx::stroke(segment, s->lastPen);
        }
        return;
    }
    if (s->flags.fast_pen) {
        QCosmeticStroker stroker(s, d->deviceRect, d->deviceRectUnclipped);
        stroker.setLegacyRoundingEnabled(s->flags.legacy_rounding);
        for (int i=0; i<lineCount; ++i) {
            QLineF line = lines[i];
            stroker.drawLine(line.p1(), line.p2());
        }
    } else {
        QPaintEngineEx::drawLines(lines, lineCount);
    }
}


template<typename Append>
static void flattenArcQuad(QPointF a, QPointF b, QPointF c, const Append &add)
{
    const auto snap = [](qreal y) -> qreal { return qFloor(y * 4 + 0.5) * 0.25; };
    const QPointF bend = a - b * 2 + c;
    const auto x = qAbs(bend.x()), y = qAbs(bend.y());
    const int steps = 2 * qMax(x, y) + qMin(x, y) >= 7.5 ? 4 : 2;
    const qreal last = snap(c.y());
    const QPointF slope = b - a;
    a.setY(snap(a.y()));
    QPointF prev = a;
    add(a);
    for (int i = 1; i < steps; ++i) {
        const qreal t = qreal(i) / steps;
        QPointF p = a + t * (2 * slope + t * bend);
        const QPointF d = p - prev;
        if (d.y() >= 2 && d.y() * 64 > qAbs(d.x())) {
            const qreal yy = qMin(last, qreal(qFloor(p.y() + 0.5)));
            p.rx() += (yy - p.y()) * d.x() / d.y();
            p.setY(yy);
        } else {
            p.setY(qMin(last, snap(p.y())));
        }
        add(p);
        prev = p;
    }
    add(QPointF(c.x(), last));
}

// Stroke regular open elliptical arcs directly in device space. As in
// Skia's conic stroker, use tangent intersections on each half quadrant.
// Fall back for tight offsets, overlapping caps or non-uniform transforms.
bool qt_drawRasterArc(QPaintEngineEx *engine, const QRectF &rect, int start, int span)
{
    const auto *s = engine->state();
    const auto &pen = s->pen;
    const qreal scale = s->matrix.m11();
    if (!(s->renderHints & QPainter::Antialiasing) || pen.style() != Qt::SolidLine
        || pen.capStyle() != Qt::RoundCap || pen.isCosmetic() || pen.brush().style() != Qt::SolidPattern
        || s->matrix.type() > QTransform::TxScale || scale != s->matrix.m22() || scale <= 0
        || span < -320 * 16 || span > 320 * 16 || qAbs(span) < 20 * 16)
        return false;
    const auto box = s->matrix.mapRect(rect);
    const qreal rx = box.width() / 2, ry = box.height() / 2;
    const qreal minRadius = qMin(rx, ry), large = qMax(rx, ry), half = pen.widthF() * scale / 2;
    // Device hairlines need the cosmetic stroker's coverage rules.
    if (!(half > 0.5 && half * 6 <= minRadius && minRadius >= 8 && large + half <= 48
          && large <= 1.5 * minRadius && qAbs(box.center().x()) < QT_RASTER_COORD_LIMIT - 48
          && qAbs(box.center().y()) < QT_RASTER_COORD_LIMIT - 48))
        return false;

    struct Sample { QPointF point, normal; };
    Sample arc[9];
    constexpr int quarter = 90 * 16, eighth = quarter / 2;
    const int quadrants = qAbs(span) / quarter;
    const int remainder = qAbs(span) % quarter;
    const int pieces = 2 * quadrants + (remainder + eighth - 1) / eighth;
    const qreal radians = M_PI / (180 * 16);
    const qreal angle = (start % (360 * 16)) * radians;
    for (int i = 0; i <= pieces; ++i) {
        const qreal offset = i <= 2 * quadrants ? i * eighth
                : quadrants * quarter + qreal(remainder) * (i - 2 * quadrants) / (pieces - 2 * quadrants);
        const qreal a = angle + offset * (span < 0 ? -radians : radians);
        const qreal x = qCos(a), y = -qSin(a);
        const QPointF n(ry * x, rx * y);
        arc[i] = {box.center() + QPointF(rx * x, ry * y), n / qSqrt(QPointF::dotProduct(n, n))};
    }
    const auto chord = arc[pieces].point - arc[0].point;
    // Keep the regular stroker when the caps dominate a short arc.
    if (QPointF::dotProduct(chord, chord) <= 16 * half * half)
        return false;

    // Up to 16 side quadratics and four cap quadratics, each split
    // at most once at a Y extremum, with at most five vertices per part.
    QPointF points[200];
    int count = 0;
    const auto add = [&](QPointF p) {
        Q_ASSERT(count < 200);
        points[count++] = (p - QPointF(s->matrix.dx(), s->matrix.dy())) / scale;
    };
    const auto monotone = [&](QPointF a, QPointF b, QPointF c) {
        if (a.y() <= c.y()) {
            flattenArcQuad(a, b, c, add);
        } else {
            const int first = count;
            flattenArcQuad(c, b, a, add);
            std::reverse(points + first, points + count);
        }
    };
    const auto quad = [&](QPointF a, QPointF b, QPointF c) {
        if ((b.y() - a.y()) * (b.y() - c.y()) > 0) {
            const qreal t = (a.y() - b.y()) / (a.y() - 2 * b.y() + c.y());
            const QPointF u = a + t * (b - a), v = b + t * (c - b);
            const QPointF m = u + t * (v - u);
            monotone(a, u, m);
            monotone(m, v, c);
        } else {
            monotone(a, b, c);
        }
    };
    const auto tangent = [](QPointF n) { return QPointF(n.y(), -n.x()); };
    for (int side : {1, -1}) {
        int i = side > 0 ? 0 : pieces;
        for (int j = 0; j < pieces; ++j, i += side) {
            const auto &a = arc[i], &b = arc[i + side];
            const QPointF u = a.point + side * half * a.normal;
            const QPointF v = b.point + side * half * b.normal;
            const auto d = tangent(a.normal);
            const qreal k = QPointF::dotProduct(v - u, b.normal) / QPointF::dotProduct(d, b.normal);
            quad(u, u + k * d, v);
        }
        const auto &end = arc[i];
        const QPointF n = end.normal * (side * half);
        const QPointF t = tangent(n) * (span > 0 ? 1 : -1);
        quad(end.point + n, end.point + (n + t) * (M_SQRT2 - 0.5), end.point + t);
        quad(end.point + t, end.point + (t - n) * (M_SQRT2 - 0.5), end.point - n);
    }
    QVectorPath path(reinterpret_cast<const qreal *>(points), count, nullptr,
                     QVectorPath::PolygonHint | QVectorPath::ImplicitClose);
    engine->fill(path, pen.brush());
    return true;
}

// For small axis-aligned arcs the offset of a cubic followed by another
// flattening pass introduces visible errors on both sides of a thin border.
// Construct tangent quadratics at 45 degree intervals instead. As in Skia's
// analytic edge walker, snap y to quarter pixels, preserving the slope on
// steep edges. Keep this quantization local to regular, closed borders.
static bool drawArcBorder(QRasterPaintEngine *engine, const QRasterPaintEngineState *s,
                          const QRectF &rect, qreal rx, qreal ry)
{
    if (!s->flags.antialiased || s->brush.style() != Qt::NoBrush
        || s->pen.style() != Qt::SolidLine || s->pen.isCosmetic()
        || s->pen.brush().style() != Qt::SolidPattern || !rect.isValid()
        || s->matrix.type() > QTransform::TxScale || s->matrix.m11() <= 0
        || s->matrix.m11() != s->matrix.m22())
        return false;
    const qreal scale = s->matrix.m11();
    const qreal half = s->pen.widthF() * scale * 0.5;
    const auto box = s->matrix.mapRect(rect);
    rx = qMin(rx * scale, box.width() / 2);
    ry = qMin(ry * scale, box.height() / 2);
    const auto minRadius = qMin(rx, ry), large = qMax(rx, ry);
    if (!(half >= 0.5 && box.left() > -QT_RASTER_COORD_LIMIT && box.top() > -QT_RASTER_COORD_LIMIT
          && box.right() < QT_RASTER_COORD_LIMIT && box.bottom() < QT_RASTER_COORD_LIMIT
          && minRadius - half >= 4 && large + half <= 48
          && large <= 1.5 * minRadius && half * large * 2 < minRadius * minRadius))
        return false;
    if (s->clipEnabled) {
        // A clip entirely inside the hollow center cannot touch a straight
        // edge or a corner. Leave one device pixel for AA rounding.
        const qreal dx = rx + half + 1, dy = ry + half + 1;
        const QRectF interior = box.adjusted(dx, dy, -dx, -dy);
        if (interior.isValid() && interior.contains(engine->clipBoundingRect()))
            return true;
    }
    // Two contours, each with eight arcs and at most five points per arc.
    constexpr int capacity = 2 * 8 * 5;
    QPointF points[capacity];
    QPainterPath::ElementType types[capacity];
    int count = 0;
    const auto add = [&](QPointF p) {
        Q_ASSERT(count < capacity);
        points[count] = (p - QPointF(s->matrix.dx(), s->matrix.dy())) / scale;
        types[count++] = QPainterPath::LineToElement;
    };
    const auto quad = [&](QPointF a, QPointF b, QPointF c) { flattenArcQuad(a, b, c, add); };
    const qreal norm = qSqrt(rx * rx + ry * ry);
    for (qreal offset : { half, -half }) {
        const int begin = count;
        const qreal x = rx + offset, y = ry + offset;
        const qreal mx = rx * M_SQRT1_2 + offset * ry / norm;
        const qreal my = ry * M_SQRT1_2 + offset * rx / norm;
        const qreal cx = mx - (y - my) * rx / ry;
        const qreal cy = my - (x - mx) * ry / rx;
        for (int sign : { 1, -1 }) {
            const int side = count;
            const qreal u = sign > 0 ? box.right() - rx : box.left() + rx;
            const qreal v = box.top() + ry, w = box.bottom() - ry;
            const QPointF upper(u + sign * mx, v - my), lower(u + sign * mx, w + my);
            quad({u, v - y}, {u + sign * cx, v - y}, upper);
            quad(upper, {u + sign * x, v - cy}, {u + sign * x, v});
            quad({u + sign * x, w}, {u + sign * x, w + cy}, lower);
            quad(lower, {u + sign * cx, w + y}, {u, w + y});
            if (sign < 0)
                std::reverse(points + side, points + count);
        }
        types[begin] = QPainterPath::MoveToElement;
    }
    QVectorPath path(reinterpret_cast<const qreal *>(points), count, types,
                     QVectorPath::PolygonHint | QVectorPath::OddEvenFill);
    engine->fill(path, s->pen.brush());
    return true;
}

/*!
    \reimp
*/
void QRasterPaintEngine::drawRoundedRect(const QRectF &rect, qreal rx, qreal ry, Qt::SizeMode mode)
{
    const auto *s = state();
    if (s->clipEnabled && s->matrix.type() == QTransform::TxNone && s->pen.style() == Qt::NoPen
        && rect.isValid() && !clipBoundingRect().intersects(rect))
        return;
    if (mode == Qt::AbsoluteSize && drawArcBorder(this, s, rect, rx, ry))
        return;
    QPaintEngineEx::drawRoundedRect(rect, rx, ry, mode);
}

void QRasterPaintEngine::drawEllipse(const QRectF &rect)
{
    Q_D(QRasterPaintEngine);
    QRasterPaintEngineState *s = state();

    ensurePen();
    if (((qpen_style(s->lastPen) == Qt::SolidLine && s->flags.fast_pen)
           || (qpen_style(s->lastPen) == Qt::NoPen))
        && !s->flags.antialiased
        && qMax(rect.width(), rect.height()) < QT_RASTER_COORD_LIMIT
        && !rect.isEmpty()
        && s->matrix.type() <= QTransform::TxScale) // no shear
    {
        ensureBrush();
        const QRectF r = s->matrix.mapRect(rect);
        ProcessSpans penBlend = d->getPenFunc(r, &s->penData);
        ProcessSpans brushBlend = d->getBrushFunc(r, &s->brushData);
        const QRect brect = QRect(int(r.x()), int(r.y()),
                                  int_dim(r.x(), r.width()),
                                  int_dim(r.y(), r.height()));
        if (brect == r) {
            drawEllipse_midpoint_i(brect, d->deviceRect, penBlend, brushBlend,
                                   &s->penData, &s->brushData);
            return;
        }
    }
    if (drawArcBorder(this, s, rect, rect.width() / 2, rect.height() / 2))
        return;
    QPaintEngineEx::drawEllipse(rect);
}


#ifdef Q_OS_WIN
/*!
    \internal
*/
void QRasterPaintEngine::setDC(HDC hdc) {
    Q_D(QRasterPaintEngine);
    d->hdc = hdc;
}

/*!
    \internal
*/
HDC QRasterPaintEngine::getDC() const
{
    Q_D(const QRasterPaintEngine);
    return d->hdc;
}

/*!
    \internal
*/
void QRasterPaintEngine::releaseDC(HDC) const
{
}

#endif

/*!
    \internal
*/
bool QRasterPaintEngine::requiresPretransformedGlyphPositions(QFontEngine *fontEngine, const QTransform &m) const
{
    // Cached glyphs always require pretransformed positions
    if (shouldDrawCachedGlyphs(fontEngine, m))
        return true;

    // Otherwise let the base-class decide based on the transform
    return QPaintEngineEx::requiresPretransformedGlyphPositions(fontEngine, m);
}

/*!
   Returns whether glyph caching is supported by the font engine
   \a fontEngine with the given transform \a m applied.
*/
bool QRasterPaintEngine::shouldDrawCachedGlyphs(QFontEngine *fontEngine, const QTransform &m) const
{
    // The raster engine does not support projected cached glyph drawing
    if (m.type() >= QTransform::TxProject)
        return false;

#ifdef Q_OS_MACOS
    if (useCoreTextMasks(fontEngine, m))
        return true;
#endif

    // The font engine might not support filling the glyph cache
    // with the given transform applied, in which case we need to
    // fall back to the QPainterPath code-path. This does not apply
    // for engines with internal caching, as we don't use the engine
    // to fill up our cache in that case.
    if (!fontEngine->hasInternalCaching() && !fontEngine->supportsTransformation(m))
        return false;

#ifdef Q_OS_WIN
    // Positioned masks are independently bounded. Avoid converting large
    // glyphs to outlines when both dimensions still fit in a small strike.
    if (QPaintEngineEx::shouldDrawCachedGlyphs(fontEngine, m))
        return true;
    static const bool largeMasks = qgetenv("PIXPIN_QT_FONT_HINTING") == "vertical"
            && qgetenv("PIXPIN_QT_FONT_GAMMA") == "auto" && qgetenv("PIXPIN_QT_FONT_EDGES") != "gray"
            && !qEnvironmentVariableIsSet("QT_MAX_CACHED_GLYPH_SIZE");
    return largeMasks && fontEngine->type() == QFontEngine::DirectWrite && m.type() <= QTransform::TxScale
            && m.m11() > 0 && m.m22() > 0 && fontEngine->fontDef.pixelSize * qMax(m.m11(), m.m22()) <= 192
            && (fontEngine->glyphFormat == QFontEngine::Format_A32 || fontEngine->glyphFormat == QFontEngine::Format_None)
            && fontEngine->userData().toMap().value(QStringLiteral("positionedTextCoverage")).toBool();
#else
    return QPaintEngineEx::shouldDrawCachedGlyphs(fontEngine, m);
#endif
}

/*!
    \internal
*/
QPoint QRasterPaintEngine::coordinateOffset() const
{
    return QPoint(0, 0);
}

void QRasterPaintEngine::drawBitmap(const QPointF &pos, const QImage &image, QSpanData *fg)
{
    Q_ASSERT(fg);
    if (!fg->blend)
        return;
    Q_D(QRasterPaintEngine);

    Q_ASSERT(image.depth() == 1);

    const int spanCount = 256;
    QT_FT_Span spans[spanCount];
    int n = 0;

    // Boundaries
    int w = image.width();
    int h = image.height();
    int ymax = qMin(qRound(pos.y() + h), d->rasterBuffer->height());
    int ymin = qMax(qRound(pos.y()), 0);
    int xmax = qMin(qRound(pos.x() + w), d->rasterBuffer->width());
    int xmin = qMax(qRound(pos.x()), 0);

    int x_offset = xmin - qRound(pos.x());

    QImage::Format format = image.format();
    for (int y = ymin; y < ymax; ++y) {
        const uchar *src = image.scanLine(y - qRound(pos.y()));
        if (format == QImage::Format_MonoLSB) {
            for (int x = 0; x < xmax - xmin; ++x) {
                int src_x = x + x_offset;
                uchar pixel = src[src_x >> 3];
                if (!pixel) {
                    x += 7 - (src_x%8);
                    continue;
                }
                if (pixel & (0x1 << (src_x & 7))) {
                    spans[n].x = xmin + x;
                    spans[n].y = y;
                    spans[n].coverage = 255;
                    int len = 1;
                    while (src_x+1 < w && src[(src_x+1) >> 3] & (0x1 << ((src_x+1) & 7))) {
                        ++src_x;
                        ++len;
                    }
                    spans[n].len = ((len + spans[n].x) > xmax) ? (xmax - spans[n].x) : len;
                    x += len;
                    ++n;
                    if (n == spanCount) {
                        fg->blend(n, spans, fg);
                        n = 0;
                    }
                }
            }
        } else {
            for (int x = 0; x < xmax - xmin; ++x) {
                int src_x = x + x_offset;
                uchar pixel = src[src_x >> 3];
                if (!pixel) {
                    x += 7 - (src_x%8);
                    continue;
                }
                if (pixel & (0x80 >> (x & 7))) {
                    spans[n].x = xmin + x;
                    spans[n].y = y;
                    spans[n].coverage = 255;
                    int len = 1;
                    while (src_x+1 < w && src[(src_x+1) >> 3] & (0x80 >> ((src_x+1) & 7))) {
                        ++src_x;
                        ++len;
                    }
                    spans[n].len = ((len + spans[n].x) > xmax) ? (xmax - spans[n].x) : len;
                    x += len;
                    ++n;
                    if (n == spanCount) {
                        fg->blend(n, spans, fg);
                        n = 0;
                    }
                }
            }
        }
    }
    if (n) {
        fg->blend(n, spans, fg);
        n = 0;
    }
}

/*!
    \enum QRasterPaintEngine::ClipType
    \internal

    \value RectClip Indicates that the currently set clip is a single rectangle.
    \value ComplexClip Indicates that the currently set clip is a combination of several shapes.
*/

/*!
    \internal
    Returns the type of the clip currently set.
*/
QRasterPaintEngine::ClipType QRasterPaintEngine::clipType() const
{
    Q_D(const QRasterPaintEngine);

    const QClipData *clip = d->clip();
    if (!clip || clip->hasRectClip)
        return RectClip;
    else
        return ComplexClip;
}

/*!
    \internal
    Returns the bounding rect of the currently set clip.
*/
QRectF QRasterPaintEngine::clipBoundingRect() const
{
    Q_D(const QRasterPaintEngine);

    const QClipData *clip = d->clip();

    if (!clip)
        return d->deviceRect;

    if (clip->hasRectClip)
        return clip->clipRect;

    return QRectF(clip->xmin, clip->ymin, clip->xmax - clip->xmin, clip->ymax - clip->ymin);
}

void QRasterPaintEnginePrivate::initializeRasterizer(QSpanData *data)
{
    Q_Q(QRasterPaintEngine);
    QRasterPaintEngineState *s = q->state();

    rasterizer->setAntialiased(s->flags.antialiased);
    rasterizer->setLegacyRoundingEnabled(s->flags.legacy_rounding);

    QRect clipRect(deviceRect);
    ProcessSpans blend;
    // ### get from optimized rectbased QClipData

    const QClipData *c = clip();
    if (c) {
        const QRect r(QPoint(c->xmin, c->ymin),
                      QSize(c->xmax - c->xmin, c->ymax - c->ymin));
        clipRect = clipRect.intersected(r);
        blend = data->blend;
    } else {
        blend = data->unclipped_blend;
    }

    rasterizer->setClipRect(clipRect);
    rasterizer->initialize(blend, data);
}

void QRasterPaintEnginePrivate::rasterize(QT_FT_Outline *outline,
                                          ProcessSpans callback,
                                          QSpanData *spanData, QRasterBuffer *rasterBuffer)
{
    if (!callback || !outline)
        return;

    Q_Q(QRasterPaintEngine);
    QRasterPaintEngineState *s = q->state();

    if (!s->flags.antialiased) {
        initializeRasterizer(spanData);

        const Qt::FillRule fillRule = outline->flags == QT_FT_OUTLINE_NONE
                                      ? Qt::WindingFill
                                      : Qt::OddEvenFill;

        rasterizer->rasterize(outline, fillRule);
        return;
    }

    rasterize(outline, callback, (void *)spanData, rasterBuffer);
}

extern "C" {
    int q_gray_rendered_spans(QT_FT_Raster raster);
}

static inline uchar *alignAddress(uchar *address, quintptr alignmentMask)
{
    return (uchar *)(((quintptr)address + alignmentMask) & ~alignmentMask);
}

void QRasterPaintEnginePrivate::rasterize(QT_FT_Outline *outline,
                                          ProcessSpans callback,
                                          void *userData, QRasterBuffer *)
{
    if (!callback || !outline)
        return;

    Q_Q(QRasterPaintEngine);
    QRasterPaintEngineState *s = q->state();

    if (!s->flags.antialiased) {
        rasterizer->setAntialiased(s->flags.antialiased);
        rasterizer->setLegacyRoundingEnabled(s->flags.legacy_rounding);
        rasterizer->setClipRect(deviceRect);
        rasterizer->initialize(callback, userData);

        const Qt::FillRule fillRule = outline->flags == QT_FT_OUTLINE_NONE
                                      ? Qt::WindingFill
                                      : Qt::OddEvenFill;

        rasterizer->rasterize(outline, fillRule);
        return;
    }

    // Initial size for raster pool is MINIMUM_POOL_SIZE so as to
    // minimize memory reallocations. However if initial size for
    // raster pool is changed for lower value, reallocations will
    // occur normally.
    int rasterPoolSize = MINIMUM_POOL_SIZE;
    uchar rasterPoolOnStack[MINIMUM_POOL_SIZE + 0xf];
    uchar *rasterPoolBase = alignAddress(rasterPoolOnStack, 0xf);
    uchar *rasterPoolOnHeap = nullptr;

    // The coverage recorder uses the same sparse area map as a band
    // worker. Lend it the calling thread's pool, isolating nested paints
    // that may be triggered by a span callback.
    QByteArray scratch;
    const bool reusePool = callback == RasterRecorder::record && outline->n_points >= 12
            && (outline->n_points >= 32
                || (outlineMapper && outlineMapper->outline() == outline
                    && outlineMapper->controlPointRect.width() <= 64
                    && outlineMapper->controlPointRect.height() <= 64));
    if (reusePool) {
        scratch.swap(rasterScratch());
        rasterPoolSize = outline->n_points < 32 ? 65536 : 1024 * 1024;
        if (scratch.size() < rasterPoolSize + 15)
            scratch.resize(rasterPoolSize + 15);
        rasterPoolBase = alignAddress(reinterpret_cast<uchar *>(scratch.data()), 0xf);
    }

    qt_ft_grays_raster.raster_reset(*grayRaster.data(), rasterPoolBase, rasterPoolSize);

    void *data = userData;

    QT_FT_BBox clip_box = { deviceRect.x(),
                            deviceRect.y(),
                            deviceRect.x() + deviceRect.width(),
                            deviceRect.y() + deviceRect.height() };

    QT_FT_Raster_Params rasterParams;
    rasterParams.target = nullptr;
    rasterParams.source = outline;
    rasterParams.flags = QT_FT_RASTER_FLAG_CLIP;
    if (outline->n_points >= 32 || reusePool)
        rasterParams.flags |= QT_FT_RASTER_FLAG_DENSE;
#ifdef Q_OS_WIN
    if (rasterBuffer->textOutlineMask)
        rasterParams.flags |= QT_FT_RASTER_FLAG_DENSE;
#endif
    rasterParams.gray_spans = nullptr;
    rasterParams.black_spans = nullptr;
    rasterParams.bit_test = nullptr;
    rasterParams.bit_set = nullptr;
    rasterParams.user = data;
    rasterParams.clip_box = clip_box;

    bool done = false;
    int error;

    int rendered_spans = 0;

    while (!done) {

        rasterParams.flags |= (QT_FT_RASTER_FLAG_AA | QT_FT_RASTER_FLAG_DIRECT);
        rasterParams.gray_spans = callback;
        rasterParams.skip_spans = rendered_spans;
        error = qt_ft_grays_raster.raster_render(*grayRaster.data(), &rasterParams);

        // Out of memory, reallocate some more and try again...
        if (error == -6) { // ErrRaster_OutOfMemory from qgrayraster.c
            rasterPoolSize *= 2;
            if (rasterPoolSize > 1024 * 1024) {
                qWarning("QPainter: Rasterization of primitive failed");
                break;
            }

            rendered_spans += q_gray_rendered_spans(*grayRaster.data());

            free(rasterPoolOnHeap);
            rasterPoolOnHeap = (uchar *)malloc(rasterPoolSize + 0xf);

            Q_CHECK_PTR(rasterPoolOnHeap); // note: we just freed the old rasterPoolBase. I hope it's not fatal.

            rasterPoolBase = alignAddress(rasterPoolOnHeap, 0xf);

            qt_ft_grays_raster.raster_done(*grayRaster.data());
            qt_ft_grays_raster.raster_new(grayRaster.data());
            qt_ft_grays_raster.raster_reset(*grayRaster.data(), rasterPoolBase, rasterPoolSize);
        } else {
            done = true;
        }
    }

    free(rasterPoolOnHeap);
    if (reusePool)
        scratch.swap(rasterScratch());
}

void QRasterPaintEnginePrivate::recalculateFastImages()
{
    Q_Q(QRasterPaintEngine);
    QRasterPaintEngineState *s = q->state();

    s->flags.fast_images = !(s->renderHints & QPainter::SmoothPixmapTransform)
                           && s->matrix.type() <= QTransform::TxShear;
}

bool QRasterPaintEnginePrivate::canUseFastImageBlending(QPainter::CompositionMode mode, const QImage &image) const
{
    Q_Q(const QRasterPaintEngine);
    const QRasterPaintEngineState *s = q->state();

    return s->flags.fast_images
           && (mode == QPainter::CompositionMode_SourceOver
               || (mode == QPainter::CompositionMode_Source
                   && !image.hasAlphaChannel()));
}

bool QRasterPaintEnginePrivate::canUseImageBlitting(QPainter::CompositionMode mode, const QImage &image, const QPointF &pt, const QRectF &sr) const
{
    Q_Q(const QRasterPaintEngine);

    if (!(mode == QPainter::CompositionMode_Source
          || (mode == QPainter::CompositionMode_SourceOver
              && !image.hasAlphaChannel())))
        return false;

    const QRasterPaintEngineState *s = q->state();
    Q_ASSERT(s->matrix.type() <= QTransform::TxTranslate || s->matrix.type() == QTransform::TxRotate);

    if (s->intOpacity != 256
        || image.depth() < 8
        || ((s->renderHints & (QPainter::SmoothPixmapTransform | QPainter::Antialiasing))
            && (!isPixelAligned(pt) || !isPixelAligned(sr))))
        return false;

    QImage::Format dFormat = rasterBuffer->format;
    QImage::Format sFormat = image.format();
    // Formats must match or source format must be a subset of destination format
    if (dFormat != sFormat && image.pixelFormat().alphaUsage() == QPixelFormat::IgnoresAlpha) {
        if ((sFormat == QImage::Format_RGB32 && dFormat == QImage::Format_ARGB32)
            || (sFormat == QImage::Format_RGBX8888 && dFormat == QImage::Format_RGBA8888)
            || (sFormat == QImage::Format_RGBX64 && dFormat == QImage::Format_RGBA64))
            sFormat = dFormat;
        else
            sFormat = qt_maybeAlphaVersionWithSameDepth(sFormat); // this returns premul formats
    }
    return (dFormat == sFormat);
}

QImage QRasterBuffer::colorizeBitmap(const QImage &image, const QColor &color)
{
    Q_ASSERT(image.depth() == 1);

    const QImage sourceImage = image.convertToFormat(QImage::Format_MonoLSB);
    QImage dest = QImage(sourceImage.size(), QImage::Format_ARGB32_Premultiplied);

    QRgb fg = qPremultiply(color.rgba());
    QRgb bg = 0;

    int height = sourceImage.height();
    int width = sourceImage.width();
    for (int y=0; y<height; ++y) {
        const uchar *source = sourceImage.constScanLine(y);
        QRgb *target = reinterpret_cast<QRgb *>(dest.scanLine(y));
        if (!source || !target)
            QT_THROW(std::bad_alloc()); // we must have run out of memory
        for (int x=0; x < width; ++x)
            target[x] = (source[x>>3] >> (x&7)) & 1 ? fg : bg;
    }
    return dest;
}

QRasterBuffer::~QRasterBuffer()
{
}

void QRasterBuffer::init()
{
    compositionMode = QPainter::CompositionMode_SourceOver;
    monoDestinationWithClut = false;
    destColor0 = 0;
    destColor1 = 0;
}

QImage::Format QRasterBuffer::prepare(QImage *image)
{
    m_buffer = (uchar *)image->bits();
    m_width = qMin(QT_RASTER_COORD_LIMIT, image->width());
    m_height = qMin(QT_RASTER_COORD_LIMIT, image->height());
    bytes_per_pixel = image->depth()/8;
    bytes_per_line = image->bytesPerLine();

    format = image->format();
    if (image->depth() == 1 && image->colorTable().size() == 2) {
        monoDestinationWithClut = true;
        const QVector<QRgb> colorTable = image->colorTable();
        destColor0 = qPremultiply(colorTable[0]);
        destColor1 = qPremultiply(colorTable[1]);
    }

    return format;
}

QClipData::QClipData(int height)
{
    clipSpanHeight = height;
    m_clipLines = nullptr;

    allocated = 0;
    m_spans = nullptr;
    xmin = xmax = ymin = ymax = 0;
    count = 0;

    enabled = true;
    hasRectClip = hasRegionClip = false;
}

QClipData::~QClipData()
{
    if (m_clipLines)
        free(m_clipLines);
    if (m_spans)
        free(m_spans);
}

void QClipData::initialize()
{
    if (m_spans)
        return;

    if (!m_clipLines)
        m_clipLines = (ClipLine *)calloc(sizeof(ClipLine), clipSpanHeight);

    Q_CHECK_PTR(m_clipLines);
    QT_TRY {
        allocated = clipSpanHeight;
        QT_TRY {
            if (hasRegionClip) {
                const auto rects = clipRegion.begin();
                const int numRects = clipRegion.rectCount();
                const int maxSpans = (ymax - ymin) * numRects;
                allocated = qMax(allocated, maxSpans);
                m_spans = (QSpan *)malloc(allocated * sizeof(QSpan));
                Q_CHECK_PTR(m_spans);

                int y = 0;
                int firstInBand = 0;
                count = 0;
                while (firstInBand < numRects) {
                    const int currMinY = rects[firstInBand].y();
                    const int currMaxY = currMinY + rects[firstInBand].height();

                    while (y < currMinY) {
                        m_clipLines[y].spans = nullptr;
                        m_clipLines[y].count = 0;
                        ++y;
                    }

                    int lastInBand = firstInBand;
                    while (lastInBand + 1 < numRects && rects[lastInBand+1].top() == y)
                        ++lastInBand;

                    while (y < currMaxY) {

                        m_clipLines[y].spans = m_spans + count;
                        m_clipLines[y].count = lastInBand - firstInBand + 1;

                        for (int r = firstInBand; r <= lastInBand; ++r) {
                            const QRect &currRect = rects[r];
                            QSpan *span = m_spans + count;
                            span->x = currRect.x();
                            span->len = currRect.width();
                            span->y = y;
                            span->coverage = 255;
                            ++count;
                        }
                        ++y;
                    }

                    firstInBand = lastInBand + 1;
                }

                Q_ASSERT(count <= allocated);

                while (y < clipSpanHeight) {
                    m_clipLines[y].spans = nullptr;
                    m_clipLines[y].count = 0;
                    ++y;
                }

                return;
            }

            m_spans = (QSpan *)malloc(allocated * sizeof(QSpan));
            Q_CHECK_PTR(m_spans);

            if (hasRectClip) {
                int y = 0;
                while (y < ymin) {
                    m_clipLines[y].spans = nullptr;
                    m_clipLines[y].count = 0;
                    ++y;
                }

                const int len = clipRect.width();
                count = 0;
                while (y < ymax) {
                    QSpan *span = m_spans + count;
                    span->x = xmin;
                    span->len = len;
                    span->y = y;
                    span->coverage = 255;
                    ++count;

                    m_clipLines[y].spans = span;
                    m_clipLines[y].count = 1;
                    ++y;
                }

                while (y < clipSpanHeight) {
                    m_clipLines[y].spans = nullptr;
                    m_clipLines[y].count = 0;
                    ++y;
                }
            }
        } QT_CATCH(...) {
            free(m_spans); // have to free m_spans again or someone might think that we were successfully initialized.
            m_spans = nullptr;
            QT_RETHROW;
        }
    } QT_CATCH(...) {
        free(m_clipLines); // same for clipLines
        m_clipLines = nullptr;
        QT_RETHROW;
    }
}

void QClipData::fixup()
{
    Q_ASSERT(m_spans);

    if (count == 0) {
        ymin = ymax = xmin = xmax = 0;
        return;
    }

    int y = -1;
    ymin = m_spans[0].y;
    ymax = m_spans[count-1].y + 1;
    xmin = INT_MAX;
    xmax = 0;

    const int firstLeft = m_spans[0].x;
    const int firstRight = m_spans[0].x + m_spans[0].len;
    bool isRect = true;

    for (int i = 0; i < count; ++i) {
        QT_FT_Span_& span = m_spans[i];

        if (span.y != y) {
            if (span.y != y + 1 && y != -1)
                isRect = false;
            y = span.y;
            m_clipLines[y].spans = &span;
            m_clipLines[y].count = 1;
        } else
            ++m_clipLines[y].count;

        const int spanLeft = span.x;
        const int spanRight = spanLeft + span.len;

        if (spanLeft < xmin)
            xmin = spanLeft;

        if (spanRight > xmax)
            xmax = spanRight;

        if (spanLeft != firstLeft || spanRight != firstRight)
            isRect = false;
    }

    if (isRect) {
        hasRectClip = true;
        clipRect.setRect(xmin, ymin, xmax - xmin, ymax - ymin);
    }
}

/*
    Convert \a rect to clip spans.
 */
void QClipData::setClipRect(const QRect &rect)
{
    if (hasRectClip && rect == clipRect)
        return;

//    qDebug() << "setClipRect" << clipSpanHeight << count << allocated << rect;
    hasRectClip = true;
    hasRegionClip = false;
    clipRect = rect;

    xmin = rect.x();
    xmax = rect.x() + rect.width();
    ymin = qMin(rect.y(), clipSpanHeight);
    ymax = qMin(rect.y() + rect.height(), clipSpanHeight);

    if (m_spans) {
        free(m_spans);
        m_spans = nullptr;
    }

//    qDebug() << xmin << xmax << ymin << ymax;
}

/*
    Convert \a region to clip spans.
 */
void QClipData::setClipRegion(const QRegion &region)
{
    if (region.rectCount() == 1) {
        setClipRect(region.boundingRect());
        return;
    }

    hasRegionClip = true;
    hasRectClip = false;
    clipRegion = region;

    { // set bounding rect
        const QRect rect = region.boundingRect();
        xmin = rect.x();
        xmax = rect.x() + rect.width();
        ymin = rect.y();
        ymax = rect.y() + rect.height();
    }

    if (m_spans) {
        free(m_spans);
        m_spans = nullptr;
    }

}

/*!
    \internal
    spans must be sorted on y
*/
static const QSpan *qt_intersect_spans(const QClipData *clip, int *currentClip,
                                       const QSpan *spans, const QSpan *end,
                                       QSpan **outSpans, int available)
{
    const_cast<QClipData *>(clip)->initialize();

    QSpan *out = *outSpans;

    const QSpan *clipSpans = clip->m_spans + *currentClip;
    const QSpan *clipEnd = clip->m_spans + clip->count;

    while (available && spans < end ) {
        if (clipSpans >= clipEnd) {
            spans = end;
            break;
        }
        if (clipSpans->y > spans->y) {
            ++spans;
            continue;
        }
        if (spans->y != clipSpans->y) {
            if (spans->y < clip->count && clip->m_clipLines[spans->y].spans)
                clipSpans = clip->m_clipLines[spans->y].spans;
            else
                ++clipSpans;
            continue;
        }
        Q_ASSERT(spans->y == clipSpans->y);

        int sx1 = spans->x;
        int sx2 = sx1 + spans->len;
        int cx1 = clipSpans->x;
        int cx2 = cx1 + clipSpans->len;

        if (cx1 < sx1 && cx2 < sx1) {
            ++clipSpans;
            continue;
        } else if (sx1 < cx1 && sx2 < cx1) {
            ++spans;
            continue;
        }
        int x = qMax(sx1, cx1);
        int len = qMin(sx2, cx2) - x;
        if (len) {
            out->x = qMax(sx1, cx1);
            out->len = qMin(sx2, cx2) - out->x;
            out->y = spans->y;
            out->coverage = qt_div_255(spans->coverage * clipSpans->coverage);
            ++out;
            --available;
        }
        if (sx2 < cx2) {
            ++spans;
        } else {
            ++clipSpans;
        }
    }

    *outSpans = out;
    *currentClip = clipSpans - clip->m_spans;
    return spans;
}

static void qt_span_fill_clipped(int spanCount, const QSpan *spans, void *userData)
{
//     qDebug() << "qt_span_fill_clipped" << spanCount;
    QSpanData *fillData = reinterpret_cast<QSpanData *>(userData);

    Q_ASSERT(fillData->blend && fillData->unclipped_blend);

    const int NSPANS = 256;
    QSpan cspans[NSPANS];
    int currentClip = 0;
    const QSpan *end = spans + spanCount;
    while (spans < end) {
        QSpan *clipped = cspans;
        spans = qt_intersect_spans(fillData->clip, &currentClip, spans, end, &clipped, NSPANS);
//         qDebug() << "processed " << spanCount - (end - spans) << "clipped" << clipped-cspans
//                  << "span:" << cspans->x << cspans->y << cspans->len << spans->coverage;

        if (clipped - cspans)
            fillData->unclipped_blend(clipped - cspans, cspans, fillData);
    }
}

/*
    \internal
    Clip spans to \a{clip}-rectangle.
    Returns number of unclipped spans
*/
static int qt_intersect_spans(QT_FT_Span *&spans, int numSpans,
                              const QRect &clip)
{
    const short minx = clip.left();
    const short miny = clip.top();
    const short maxx = clip.right();
    const short maxy = clip.bottom();

    QT_FT_Span *end = spans + numSpans;
    while (spans < end) {
        if (spans->y >= miny)
            break;
        ++spans;
    }

    QT_FT_Span *s = spans;
    while (s < end) {
        if (s->y > maxy)
            break;
        if (s->x > maxx || s->x + s->len <= minx) {
            s->len = 0;
            ++s;
            continue;
        }
        if (s->x < minx) {
            s->len = qMin(s->len - (minx - s->x), maxx - minx + 1);
            s->x = minx;
        } else {
            s->len = qMin(s->len, ushort(maxx - s->x + 1));
        }
        ++s;
    }

    return s - spans;
}


static void qt_span_fill_clipRect(int count, const QSpan *spans,
                                  void *userData)
{
    QSpanData *fillData = reinterpret_cast<QSpanData *>(userData);
    Q_ASSERT(fillData->blend && fillData->unclipped_blend);

    Q_ASSERT(fillData->clip);
    Q_ASSERT(!fillData->clip->clipRect.isEmpty());

    QSpan *s = const_cast<QSpan *>(spans);
    // hw: check if this const_cast<> is safe!!!
    count = qt_intersect_spans(s, count,
                               fillData->clip->clipRect);
    if (count > 0)
        fillData->unclipped_blend(count, s, fillData);
}

static void qt_span_clip(int count, const QSpan *spans, void *userData)
{
    ClipData *clipData = reinterpret_cast<ClipData *>(userData);

//     qDebug() << " qt_span_clip: " << count << clipData->operation;
//     for (int i = 0; i < qMin(count, 10); ++i) {
//         qDebug() << "    " << spans[i].x << spans[i].y << spans[i].len << spans[i].coverage;
//     }

    switch (clipData->operation) {

    case Qt::IntersectClip:
        {
            QClipData *newClip = clipData->newClip;
            newClip->initialize();

            int currentClip = 0;
            const QSpan *end = spans + count;
            while (spans < end) {
                QSpan *newspans = newClip->m_spans + newClip->count;
                spans = qt_intersect_spans(clipData->oldClip, &currentClip, spans, end,
                                           &newspans, newClip->allocated - newClip->count);
                newClip->count = newspans - newClip->m_spans;
                if (spans < end) {
                    newClip->m_spans = q_check_ptr((QSpan *)realloc(newClip->m_spans, newClip->allocated*2*sizeof(QSpan)));
                    newClip->allocated *= 2;
                }
            }
        }
        break;

    case Qt::ReplaceClip:
        clipData->newClip->appendSpans(spans, count);
        break;
    case Qt::NoClip:
        break;
    }
}

class QGradientCache
{
public:
    struct CacheInfo : QSpanData::Pinnable
    {
        inline CacheInfo(QGradientStops s, int op, QGradient::InterpolationMode mode) :
            stops(std::move(s)), opacity(op), interpolationMode(mode) {}
        QRgba64 buffer64[GRADIENT_STOPTABLE_SIZE];
        QRgb buffer32[GRADIENT_STOPTABLE_SIZE];
        QGradientStops stops;
        int opacity;
        QGradient::InterpolationMode interpolationMode;
    };

    typedef QMultiHash<quint64, QSharedPointer<const CacheInfo>> QGradientColorTableHash;

    inline QSharedPointer<const CacheInfo> getBuffer(const QGradient &gradient, int opacity) {
        quint64 hash_val = 0;

        const QGradientStops stops = gradient.stops();
        for (int i = 0; i < stops.size() && i <= 2; i++)
            hash_val += stops[i].second.rgba64();

        QMutexLocker lock(&mutex);
        QGradientColorTableHash::const_iterator it = cache.constFind(hash_val);

        if (it == cache.constEnd())
            return addCacheElement(hash_val, gradient, opacity);
        else {
            do {
                const auto &cache_info = it.value();
                if (cache_info->stops == stops && cache_info->opacity == opacity && cache_info->interpolationMode == gradient.interpolationMode())
                    return cache_info;
                ++it;
            } while (it != cache.constEnd() && it.key() == hash_val);
            // an exact match for these stops and opacity was not found, create new cache
            return addCacheElement(hash_val, gradient, opacity);
        }
    }

    inline int paletteSize() const { return GRADIENT_STOPTABLE_SIZE; }
protected:
    inline int maxCacheSize() const { return 60; }
    inline void generateGradientColorTable(const QGradient& g,
                                           QRgba64 *colorTable,
                                           int size, int opacity) const;
    QSharedPointer<const CacheInfo> addCacheElement(quint64 hash_val, const QGradient &gradient, int opacity) {
        if (cache.size() == maxCacheSize()) {
            // may remove more than 1, but OK
            cache.erase(std::next(cache.begin(), QRandomGenerator::global()->bounded(maxCacheSize())));
        }
        auto cache_entry = QSharedPointer<CacheInfo>::create(gradient.stops(), opacity, gradient.interpolationMode());
        generateGradientColorTable(gradient, cache_entry->buffer64, paletteSize(), opacity);
        for (int i = 0; i < GRADIENT_STOPTABLE_SIZE; ++i)
            cache_entry->buffer32[i] = cache_entry->buffer64[i].toArgb32();
        return cache.insert(hash_val, cache_entry).value();
    }

    QGradientColorTableHash cache;
    QMutex mutex;
};

void QGradientCache::generateGradientColorTable(const QGradient& gradient, QRgba64 *colorTable, int size, int opacity) const
{
    const QGradientStops stops = gradient.stops();
    int stopCount = stops.count();
    Q_ASSERT(stopCount > 0);

    bool colorInterpolation = (gradient.interpolationMode() == QGradient::ColorInterpolation);

    if (stopCount == 2) {
        QRgba64 first_color = combineAlpha256(stops[0].second.rgba64(), opacity);
        QRgba64 second_color = combineAlpha256(stops[1].second.rgba64(), opacity);

        qreal first_stop = stops[0].first;
        qreal second_stop = stops[1].first;

        if (second_stop < first_stop) {
            quint64 tmp = first_color;
            first_color = second_color;
            second_color = tmp;
            qSwap(first_stop, second_stop);
        }

        if (colorInterpolation) {
            first_color = qPremultiply(first_color);
            second_color = qPremultiply(second_color);
        }

        int first_index = qRound(first_stop * (GRADIENT_STOPTABLE_SIZE-1));
        int second_index = qRound(second_stop * (GRADIENT_STOPTABLE_SIZE-1));

        uint red_first = uint(first_color.red()) << 16;
        uint green_first = uint(first_color.green()) << 16;
        uint blue_first = uint(first_color.blue()) << 16;
        uint alpha_first = uint(first_color.alpha()) << 16;

        uint red_second = uint(second_color.red()) << 16;
        uint green_second = uint(second_color.green()) << 16;
        uint blue_second = uint(second_color.blue()) << 16;
        uint alpha_second = uint(second_color.alpha()) << 16;

        int i = 0;
        for (; i <= qMin(GRADIENT_STOPTABLE_SIZE, first_index); ++i) {
            if (colorInterpolation)
                colorTable[i] = first_color;
            else
                colorTable[i] = qPremultiply(first_color);
        }

        if (i < second_index) {
            qreal reciprocal = qreal(1) / (second_index - first_index);

            int red_delta = qRound((qreal(red_second) - red_first) * reciprocal);
            int green_delta = qRound((qreal(green_second) - green_first) * reciprocal);
            int blue_delta = qRound((qreal(blue_second) - blue_first) * reciprocal);
            int alpha_delta = qRound((qreal(alpha_second) - alpha_first) * reciprocal);

            // rounding
            red_first += 1 << 15;
            green_first += 1 << 15;
            blue_first += 1 << 15;
            alpha_first += 1 << 15;

            for (; i < qMin(GRADIENT_STOPTABLE_SIZE, second_index); ++i) {
                red_first += red_delta;
                green_first += green_delta;
                blue_first += blue_delta;
                alpha_first += alpha_delta;

                const QRgba64 color = qRgba64(red_first >> 16, green_first >> 16, blue_first >> 16, alpha_first >> 16);

                if (colorInterpolation)
                    colorTable[i] = color;
                else
                    colorTable[i] = qPremultiply(color);
            }
        }

        for (; i < GRADIENT_STOPTABLE_SIZE; ++i) {
            if (colorInterpolation)
                colorTable[i] = second_color;
            else
                colorTable[i] = qPremultiply(second_color);
        }

        return;
    }

    QRgba64 current_color = combineAlpha256(stops[0].second.rgba64(), opacity);
    if (stopCount == 1) {
        current_color = qPremultiply(current_color);
        for (int i = 0; i < size; ++i)
            colorTable[i] = current_color;
        return;
    }

    // The position where the gradient begins and ends
    qreal begin_pos = stops[0].first;
    qreal end_pos = stops[stopCount-1].first;

    int pos = 0; // The position in the color table.
    QRgba64 next_color;

    qreal incr = 1 / qreal(size); // the double increment.
    qreal dpos = 1.5 * incr; // current position in gradient stop list (0 to 1)

     // Up to first point
    colorTable[pos++] = qPremultiply(current_color);
    while (dpos <= begin_pos) {
        colorTable[pos] = colorTable[pos - 1];
        ++pos;
        dpos += incr;
    }

    int current_stop = 0; // We always interpolate between current and current + 1.

    qreal t; // position between current left and right stops
    qreal t_delta; // the t increment per entry in the color table

    if (dpos < end_pos) {
        // Gradient area
        while (dpos > stops[current_stop+1].first)
            ++current_stop;

        if (current_stop != 0)
            current_color = combineAlpha256(stops[current_stop].second.rgba64(), opacity);
        next_color = combineAlpha256(stops[current_stop+1].second.rgba64(), opacity);

        if (colorInterpolation) {
            current_color = qPremultiply(current_color);
            next_color = qPremultiply(next_color);
        }

        qreal diff = stops[current_stop+1].first - stops[current_stop].first;
        qreal c = (diff == 0) ? qreal(0) : 256 / diff;
        t = (dpos - stops[current_stop].first) * c;
        t_delta = incr * c;

        while (true) {
            Q_ASSERT(current_stop < stopCount);

            int dist = qRound(t);
            int idist = 256 - dist;

            if (colorInterpolation)
                colorTable[pos] = interpolate256(current_color, idist, next_color, dist);
            else
                colorTable[pos] = qPremultiply(interpolate256(current_color, idist, next_color, dist));

            ++pos;
            dpos += incr;

            if (dpos >= end_pos)
                break;

            t += t_delta;

            int skip = 0;
            while (dpos > stops[current_stop+skip+1].first)
                ++skip;

            if (skip != 0) {
                current_stop += skip;
                if (skip == 1)
                    current_color = next_color;
                else
                    current_color = combineAlpha256(stops[current_stop].second.rgba64(), opacity);
                next_color = combineAlpha256(stops[current_stop+1].second.rgba64(), opacity);

                if (colorInterpolation) {
                    if (skip != 1)
                        current_color = qPremultiply(current_color);
                    next_color = qPremultiply(next_color);
                }

                qreal diff = stops[current_stop+1].first - stops[current_stop].first;
                qreal c = (diff == 0) ? qreal(0) : 256 / diff;
                t = (dpos - stops[current_stop].first) * c;
                t_delta = incr * c;
            }
        }
    }

    // After last point
    current_color = qPremultiply(combineAlpha256(stops[stopCount - 1].second.rgba64(), opacity));
    while (pos < size - 1) {
        colorTable[pos] = current_color;
        ++pos;
    }

    // Make sure the last color stop is represented at the end of the table
    colorTable[size - 1] = current_color;
}

Q_GLOBAL_STATIC(QGradientCache, qt_gradient_cache)


void QSpanData::init(QRasterBuffer *rb, const QRasterPaintEngine *pe)
{
    rasterBuffer = rb;
    type = None;
    txop = 0;
    bilinear = false;
    m11 = m22 = m33 = 1.;
    m12 = m13 = m21 = m23 = dx = dy = 0.0;
    clip = pe ? pe->d_func()->clip() : nullptr;
}

Q_GUI_EXPORT extern QImage qt_imageForBrush(int brushStyle, bool invert);

void QSpanData::setup(const QBrush &brush, int alpha, QPainter::CompositionMode compositionMode)
{
    Qt::BrushStyle brushStyle = qbrush_style(brush);
    cachedGradient.reset();
    switch (brushStyle) {
    case Qt::SolidPattern: {
        type = Solid;
        QColor c = qbrush_color(brush);
        solidColor = qPremultiply(combineAlpha256(c.rgba64(), alpha));
        if (solidColor.isTransparent() && compositionMode == QPainter::CompositionMode_SourceOver)
            type = None;
        break;
    }

    case Qt::LinearGradientPattern:
        {
            type = LinearGradient;
            const QLinearGradient *g = static_cast<const QLinearGradient *>(brush.gradient());
            gradient.alphaColor = !brush.isOpaque() || alpha != 256;

            auto cacheInfo = qt_gradient_cache()->getBuffer(*g, alpha);
            gradient.colorTable32 = cacheInfo->buffer32;
#if QT_CONFIG(raster_64bit)
            gradient.colorTable64 = cacheInfo->buffer64;
#endif
            cachedGradient = std::move(cacheInfo);

            gradient.spread = g->spread();

            QLinearGradientData &linearData = gradient.linear;

            linearData.origin.x = g->start().x();
            linearData.origin.y = g->start().y();
            linearData.end.x = g->finalStop().x();
            linearData.end.y = g->finalStop().y();
            break;
        }

    case Qt::RadialGradientPattern:
        {
            type = RadialGradient;
            const QRadialGradient *g = static_cast<const QRadialGradient *>(brush.gradient());
            gradient.alphaColor = !brush.isOpaque() || alpha != 256;

            auto cacheInfo = qt_gradient_cache()->getBuffer(*g, alpha);
            gradient.colorTable32 = cacheInfo->buffer32;
#if QT_CONFIG(raster_64bit)
            gradient.colorTable64 = cacheInfo->buffer64;
#endif
            cachedGradient = std::move(cacheInfo);

            gradient.spread = g->spread();

            QRadialGradientData &radialData = gradient.radial;

            QPointF center = g->center();
            radialData.center.x = center.x();
            radialData.center.y = center.y();
            radialData.center.radius = g->centerRadius();
            QPointF focal = g->focalPoint();
            radialData.focal.x = focal.x();
            radialData.focal.y = focal.y();
            radialData.focal.radius = g->focalRadius();
        }
        break;

    case Qt::ConicalGradientPattern:
        {
            type = ConicalGradient;
            const QConicalGradient *g = static_cast<const QConicalGradient *>(brush.gradient());
            gradient.alphaColor = !brush.isOpaque() || alpha != 256;

            auto cacheInfo = qt_gradient_cache()->getBuffer(*g, alpha);
            gradient.colorTable32 = cacheInfo->buffer32;
#if QT_CONFIG(raster_64bit)
            gradient.colorTable64 = cacheInfo->buffer64;
#endif
            cachedGradient = std::move(cacheInfo);

            gradient.spread = QGradient::RepeatSpread;

            QConicalGradientData &conicalData = gradient.conical;

            QPointF center = g->center();
            conicalData.center.x = center.x();
            conicalData.center.y = center.y();
            conicalData.angle = qDegreesToRadians(g->angle());
        }
        break;

    case Qt::Dense1Pattern:
    case Qt::Dense2Pattern:
    case Qt::Dense3Pattern:
    case Qt::Dense4Pattern:
    case Qt::Dense5Pattern:
    case Qt::Dense6Pattern:
    case Qt::Dense7Pattern:
    case Qt::HorPattern:
    case Qt::VerPattern:
    case Qt::CrossPattern:
    case Qt::BDiagPattern:
    case Qt::FDiagPattern:
    case Qt::DiagCrossPattern:
        type = Texture;
        if (!tempImage)
            tempImage = new QImage();
        *tempImage = rasterBuffer->colorizeBitmap(qt_imageForBrush(brushStyle, true), brush.color());
        initTexture(tempImage, alpha, QTextureData::Tiled);
        break;
    case Qt::TexturePattern:
        type = Texture;
        if (!tempImage)
            tempImage = new QImage();

        if (qHasPixmapTexture(brush) && brush.texture().isQBitmap())
            *tempImage = rasterBuffer->colorizeBitmap(brush.textureImage(), brush.color());
        else
            *tempImage = brush.textureImage();
        initTexture(tempImage, alpha, QTextureData::Tiled, tempImage->rect());
        break;

    case Qt::NoBrush:
    default:
        type = None;
        break;
    }
    adjustSpanMethods();
}

void QSpanData::adjustSpanMethods()
{
    bitmapBlit = nullptr;
    alphamapBlit = nullptr;
    alphaRGBBlit = nullptr;

    fillRect = nullptr;

    switch(type) {
    case None:
        unclipped_blend = nullptr;
        break;
    case Solid: {
        const DrawHelper &drawHelper = qDrawHelper[rasterBuffer->format];
        unclipped_blend = drawHelper.blendColor;
        bitmapBlit = drawHelper.bitmapBlit;
        alphamapBlit = drawHelper.alphamapBlit;
        alphaRGBBlit = drawHelper.alphaRGBBlit;
        fillRect = drawHelper.fillRect;
        break;
    }
    case LinearGradient:
    case RadialGradient:
    case ConicalGradient:
        unclipped_blend = qBlendGradient;
        break;
    case Texture:
        unclipped_blend = qBlendTexture;
        if (!texture.imageData)
            unclipped_blend = nullptr;

        break;
    }
    // setup clipping
    if (!unclipped_blend) {
        blend = nullptr;
    } else if (!clip) {
        blend = unclipped_blend;
    } else if (clip->hasRectClip) {
        blend = clip->clipRect.isEmpty() ? nullptr : qt_span_fill_clipRect;
    } else {
        blend = qt_span_fill_clipped;
    }
}

void QSpanData::setupMatrix(const QTransform &matrix, int bilin)
{
    QTransform delta;
    // make sure we round off correctly in qdrawhelper.cpp
    delta.translate(1.0 / 65536, 1.0 / 65536);

    QTransform inv = (delta * matrix).inverted();
    m11 = inv.m11();
    m12 = inv.m12();
    m13 = inv.m13();
    m21 = inv.m21();
    m22 = inv.m22();
    m23 = inv.m23();
    m33 = inv.m33();
    dx = inv.dx();
    dy = inv.dy();
    txop = inv.type();
    bilinear = bilin;

    const bool affine = inv.isAffine();
    const qreal f1 = m11 * m11 + m21 * m21;
    const qreal f2 = m12 * m12 + m22 * m22;
    fast_matrix = affine
        && f1 < 1e4
        && f2 < 1e4
        && f1 > (1.0 / 65536)
        && f2 > (1.0 / 65536)
        && qAbs(dx) < 1e4
        && qAbs(dy) < 1e4;

    adjustSpanMethods();
}

void QSpanData::initTexture(const QImage *image, int alpha, QTextureData::Type _type, const QRect &sourceRect)
{
    const QImageData *d = const_cast<QImage *>(image)->data_ptr();
    if (!d || d->height == 0) {
        texture.imageData = nullptr;
        texture.width = 0;
        texture.height = 0;
        texture.x1 = 0;
        texture.y1 = 0;
        texture.x2 = 0;
        texture.y2 = 0;
        texture.bytesPerLine = 0;
        texture.format = QImage::Format_Invalid;
        texture.colorTable = nullptr;
        texture.hasAlpha = alpha != 256;
    } else {
        texture.imageData = d->data;
        texture.width = d->width;
        texture.height = d->height;

        if (sourceRect.isNull()) {
            texture.x1 = 0;
            texture.y1 = 0;
            texture.x2 = texture.width;
            texture.y2 = texture.height;
        } else {
            texture.x1 = sourceRect.x();
            texture.y1 = sourceRect.y();
            texture.x2 = qMin(texture.x1 + sourceRect.width(), d->width);
            texture.y2 = qMin(texture.y1 + sourceRect.height(), d->height);
        }

        texture.bytesPerLine = d->bytes_per_line;

        texture.format = d->format;
        texture.colorTable = (d->format <= QImage::Format_Indexed8 && !d->colortable.isEmpty()) ? &d->colortable : nullptr;
        texture.hasAlpha = image->hasAlphaChannel() || alpha != 256;
    }
    texture.const_alpha = alpha;
    texture.type = _type;

    adjustSpanMethods();
}

/*!
    \internal
    \a x and \a y is relative to the midpoint of \a rect.
*/
static inline void drawEllipsePoints(int x, int y, int length,
                                     const QRect &rect,
                                     const QRect &clip,
                                     ProcessSpans pen_func, ProcessSpans brush_func,
                                     QSpanData *pen_data, QSpanData *brush_data)
{
    if (length == 0)
        return;

    QT_FT_Span _outline[4];
    QT_FT_Span *outline = _outline;
    const int midx = rect.x() + (rect.width() + 1) / 2;
    const int midy = rect.y() + (rect.height() + 1) / 2;

    x = x + midx;
    y = midy - y;

    // topleft
    outline[0].x = midx + (midx - x) - (length - 1) - (rect.width() & 0x1);
    outline[0].len = qMin(length, x - outline[0].x);
    outline[0].y = y;
    outline[0].coverage = 255;

    // topright
    outline[1].x = x;
    outline[1].len = length;
    outline[1].y = y;
    outline[1].coverage = 255;

    // bottomleft
    outline[2].x = outline[0].x;
    outline[2].len = outline[0].len;
    outline[2].y = midy + (midy - y) - (rect.height() & 0x1);
    outline[2].coverage = 255;

    // bottomright
    outline[3].x = x;
    outline[3].len = length;
    outline[3].y = outline[2].y;
    outline[3].coverage = 255;

    if (brush_func && outline[0].x + outline[0].len < outline[1].x) {
        QT_FT_Span _fill[2];
        QT_FT_Span *fill = _fill;

        // top fill
        fill[0].x = outline[0].x + outline[0].len - 1;
        fill[0].len = qMax(0, outline[1].x - fill[0].x);
        fill[0].y = outline[1].y;
        fill[0].coverage = 255;

        // bottom fill
        fill[1].x = outline[2].x + outline[2].len - 1;
        fill[1].len = qMax(0, outline[3].x - fill[1].x);
        fill[1].y = outline[3].y;
        fill[1].coverage = 255;

        int n = (fill[0].y >= fill[1].y ? 1 : 2);
        n = qt_intersect_spans(fill, n, clip);
        if (n > 0)
            brush_func(n, fill, brush_data);
    }
    if (pen_func) {
        int n = (outline[1].y >= outline[2].y ? 2 : 4);
        n = qt_intersect_spans(outline, n, clip);
        if (n > 0)
            pen_func(n, outline, pen_data);
    }
}

/*!
    \internal
    Draws an ellipse using the integer point midpoint algorithm.
*/
static void drawEllipse_midpoint_i(const QRect &rect, const QRect &clip,
                                   ProcessSpans pen_func, ProcessSpans brush_func,
                                   QSpanData *pen_data, QSpanData *brush_data)
{
    const qreal a = qreal(rect.width()) / 2;
    const qreal b = qreal(rect.height()) / 2;
    qreal d = b*b - (a*a*b) + 0.25*a*a;

    int x = 0;
    int y = (rect.height() + 1) / 2;
    int startx = x;

    // region 1
    while (a*a*(2*y - 1) > 2*b*b*(x + 1)) {
        if (d < 0) { // select E
            d += b*b*(2*x + 3);
            ++x;
        } else {     // select SE
            d += b*b*(2*x + 3) + a*a*(-2*y + 2);
            drawEllipsePoints(startx, y, x - startx + 1, rect, clip,
                              pen_func, brush_func, pen_data, brush_data);
            startx = ++x;
            --y;
        }
    }
    drawEllipsePoints(startx, y, x - startx + 1, rect, clip,
                      pen_func, brush_func, pen_data, brush_data);

    // region 2
    d = b*b*(x + 0.5)*(x + 0.5) + a*a*((y - 1)*(y - 1) - b*b);
    const int miny = rect.height() & 0x1;
    while (y > miny) {
        if (d < 0) { // select SE
            d += b*b*(2*x + 2) + a*a*(-2*y + 3);
            ++x;
        } else {     // select S
            d += a*a*(-2*y + 3);
        }
        --y;
        drawEllipsePoints(x, y, 1, rect, clip,
                          pen_func, brush_func, pen_data, brush_data);
    }
}

/*!
    \fn void QRasterPaintEngine::drawPoints(const QPoint *points, int pointCount)
    \overload
    \reimp
*/


#ifdef QT_DEBUG_DRAW
void dumpClip(int width, int height, const QClipData *clip)
{
    QImage clipImg(width, height, QImage::Format_ARGB32_Premultiplied);
    clipImg.fill(0xffff0000);

    int x0 = width;
    int x1 = 0;
    int y0 = height;
    int y1 = 0;

    ((QClipData *) clip)->spans(); // Force allocation of the spans structure...

    for (int i = 0; i < clip->count; ++i) {
        const QSpan *span = ((QClipData *) clip)->spans() + i;
        for (int j = 0; j < span->len; ++j)
            clipImg.setPixel(span->x + j, span->y, 0xffffff00);
        x0 = qMin(x0, int(span->x));
        x1 = qMax(x1, int(span->x + span->len - 1));

        y0 = qMin(y0, int(span->y));
        y1 = qMax(y1, int(span->y));
    }

    static int counter = 0;

    Q_ASSERT(y0 >= 0);
    Q_ASSERT(x0 >= 0);
    Q_ASSERT(y1 >= 0);
    Q_ASSERT(x1 >= 0);

    fprintf(stderr,"clip %d: %d %d - %d %d\n", counter, x0, y0, x1, y1);
    clipImg.save(QString::fromLatin1("clip-%0.png").arg(counter++));
}
#endif


QT_END_NAMESPACE
