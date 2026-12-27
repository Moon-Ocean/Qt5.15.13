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

#ifndef QT_NO_DIRECTWRITE

#include "qwindowsfontenginedirectwrite_p.h"
#include "qwindowsfontdatabase_p.h"
#include "../../../gui/painting/qwindowsglyphbatch_p.h"

#include <QtCore/QtEndian>
#include <QtCore/qscopeguard.h>
#include <QtCore/QVarLengthArray>
#include <QtCore/QFile>
#include <private/qstringiterator_p.h>
#include <QtCore/private/qsystemlibrary_p.h>
#include <QtCore/private/qwinregistry_p.h>
#include <QtGui/private/qguiapplication_p.h>
#include <qpa/qplatformintegration.h>
#include <QtGui/private/qhighdpiscaling_p.h>
#include <QtGui/qpainterpath.h>

#if defined(QT_USE_DIRECTWRITE2)
#  include <dwrite_2.h>
#else
#  include <dwrite.h>
#endif

#include <d2d1.h>

QT_BEGIN_NAMESPACE

// Clang does not consider __declspec(nothrow) as nothrow
QT_WARNING_DISABLE_CLANG("-Wmicrosoft-exception-spec")

// Convert from design units to logical pixels
#define DESIGN_TO_LOGICAL(DESIGN_UNIT_VALUE) \
    QFixed::fromReal((qreal(DESIGN_UNIT_VALUE) / qreal(m_unitsPerEm)) * fontDef.pixelSize)

namespace {

    class GeometrySink: public IDWriteGeometrySink
    {
        Q_DISABLE_COPY_MOVE(GeometrySink)
    public:
        GeometrySink(QPainterPath *path)
            : m_refCount(0), m_path(path)
        {
            Q_ASSERT(m_path != 0);
        }
        virtual ~GeometrySink() = default;

        IFACEMETHOD_(void, AddBeziers)(const D2D1_BEZIER_SEGMENT *beziers, UINT bezierCount);
        IFACEMETHOD_(void, AddLines)(const D2D1_POINT_2F *points, UINT pointCount);
        IFACEMETHOD_(void, BeginFigure)(D2D1_POINT_2F startPoint, D2D1_FIGURE_BEGIN figureBegin);
        IFACEMETHOD(Close)();
        IFACEMETHOD_(void, EndFigure)(D2D1_FIGURE_END figureEnd);
        IFACEMETHOD_(void, SetFillMode)(D2D1_FILL_MODE fillMode);
        IFACEMETHOD_(void, SetSegmentFlags)(D2D1_PATH_SEGMENT vertexFlags);

        IFACEMETHOD_(unsigned long, AddRef)();
        IFACEMETHOD_(unsigned long, Release)();
        IFACEMETHOD(QueryInterface)(IID const &riid, void **ppvObject);

    private:
        inline static QPointF fromD2D1_POINT_2F(const D2D1_POINT_2F &inp)
        {
            return QPointF(inp.x, inp.y);
        }

        unsigned long m_refCount;
        QPointF m_startPoint;
        QPainterPath *m_path;
    };

    void GeometrySink::AddBeziers(const D2D1_BEZIER_SEGMENT *beziers,
                                  UINT bezierCount)
    {
        for (uint i=0; i<bezierCount; ++i) {
            QPointF c1 = fromD2D1_POINT_2F(beziers[i].point1);
            QPointF c2 = fromD2D1_POINT_2F(beziers[i].point2);
            QPointF p2 = fromD2D1_POINT_2F(beziers[i].point3);

            m_path->cubicTo(c1, c2, p2);
        }
    }

    void GeometrySink::AddLines(const D2D1_POINT_2F *points, UINT pointsCount)
    {
        for (uint i=0; i<pointsCount; ++i)
            m_path->lineTo(fromD2D1_POINT_2F(points[i]));
    }

    void GeometrySink::BeginFigure(D2D1_POINT_2F startPoint,
                                   D2D1_FIGURE_BEGIN /*figureBegin*/)
    {
        m_startPoint = fromD2D1_POINT_2F(startPoint);
        m_path->moveTo(m_startPoint);
    }

    IFACEMETHODIMP GeometrySink::Close()
    {
        return E_NOTIMPL;
    }

    void GeometrySink::EndFigure(D2D1_FIGURE_END figureEnd)
    {
        if (figureEnd == D2D1_FIGURE_END_CLOSED)
            m_path->closeSubpath();
    }

    void GeometrySink::SetFillMode(D2D1_FILL_MODE fillMode)
    {
        m_path->setFillRule(fillMode == D2D1_FILL_MODE_ALTERNATE
                            ? Qt::OddEvenFill
                            : Qt::WindingFill);
    }

    void GeometrySink::SetSegmentFlags(D2D1_PATH_SEGMENT /*vertexFlags*/)
    {
        /* Not implemented */
    }

    IFACEMETHODIMP_(unsigned long) GeometrySink::AddRef()
    {
        return InterlockedIncrement(&m_refCount);
    }

    IFACEMETHODIMP_(unsigned long) GeometrySink::Release()
    {
        unsigned long newCount = InterlockedDecrement(&m_refCount);
        if (newCount == 0)
        {
            delete this;
            return 0;
        }

        return newCount;
    }

    IFACEMETHODIMP GeometrySink::QueryInterface(IID const &riid, void **ppvObject)
    {
        if (__uuidof(IDWriteGeometrySink) == riid) {
            *ppvObject = this;
        } else if (__uuidof(IUnknown) == riid) {
            *ppvObject = this;
        } else {
            *ppvObject = NULL;
            return E_FAIL;
        }

        AddRef();
        return S_OK;
    }

}

static DWRITE_RENDERING_MODE hintingPreferenceToRenderingMode(QFont::HintingPreference hintingPreference)
{
    if (QHighDpiScaling::isActive() && hintingPreference == QFont::PreferDefaultHinting)
        hintingPreference = QFont::PreferVerticalHinting;

    switch (hintingPreference) {
    case QFont::PreferNoHinting:
        return DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL_SYMMETRIC;
    case QFont::PreferVerticalHinting:
        return DWRITE_RENDERING_MODE_CLEARTYPE_NATURAL;
    default:
        return DWRITE_RENDERING_MODE_CLEARTYPE_GDI_CLASSIC;
    }
}

// HarfBuzz asks for nominal advances one glyph at a time. Keep the unscaled
// widths for this face even when DirectWrite evicts its internal metrics.
// Allocate pages on demand so a few high glyph IDs don't require a full table.
struct QWindowsFontEngineDirectWrite::AdvanceCache
{
    struct Page {
        // Zero means absent. A zero-width mark is cached as 1.
        UINT32 entries[256] = {};
    };
    QScopedPointer<Page> pages[256];

    bool lookup(UINT16 glyph, UINT32 *width) const
    {
        const Page *page = pages[glyph >> 8].data();
        const UINT32 entry = page ? page->entries[glyph & 0xff] : 0;
        if (!entry)
            return false;
        *width = entry - 1;
        return true;
    }

    void insert(UINT16 glyph, UINT32 width)
    {
        auto &page = pages[glyph >> 8];
        if (!page)
            page.reset(new Page);
        page->entries[glyph & 0xff] = width + 1;
    }
};

/*!
    \class QWindowsFontEngineDirectWrite
    \brief Windows font engine using Direct Write.
    \internal

    Font engine for subpixel positioned text on Windows Vista
    (with platform update) and Windows 7. If selected during
    configuration, the engine will be selected only when the hinting
    preference of a font is set to None or Vertical hinting. The font
    database uses most of the same logic but creates a direct write
    font based on the LOGFONT rather than a GDI handle.

    Will probably be superseded by a common Free Type font engine in Qt 5.X.
*/

QWindowsFontEngineDirectWrite::QWindowsFontEngineDirectWrite(IDWriteFontFace *directWriteFontFace,
                                                             qreal pixelSize,
                                                             const QSharedPointer<QWindowsFontEngineData> &d)
    : QFontEngine(DirectWrite)
    , m_fontEngineData(d)
    , m_directWriteFontFace(directWriteFontFace)
    , m_directWriteBitmapRenderTarget(0)
    , m_lineThickness(-1)
    , m_unitsPerEm(-1)
    , m_ascent(-1)
    , m_capHeight(-1)
    , m_descent(-1)
    , m_xHeight(-1)
    , m_lineGap(-1)
{
    qCDebug(lcQpaFonts) << __FUNCTION__ << pixelSize;

    Q_ASSERT(m_directWriteFontFace);

    m_fontEngineData->directWriteFactory->AddRef();
    m_directWriteFontFace->AddRef();

    fontDef.pixelSize = pixelSize;
    collectMetrics();
    cache_cost = (m_ascent.toInt() + m_descent.toInt()) * m_xHeight.toInt() * 2000;
}

QWindowsFontEngineDirectWrite::~QWindowsFontEngineDirectWrite()
{
    qCDebug(lcQpaFonts) << __FUNCTION__;

    m_fontEngineData->directWriteFactory->Release();
    m_directWriteFontFace->Release();

    if (m_directWriteBitmapRenderTarget != 0)
        m_directWriteBitmapRenderTarget->Release();

    if (!m_uniqueFamilyName.isEmpty()) {
        QPlatformFontDatabase *pfdb = QGuiApplicationPrivate::platformIntegration()->fontDatabase();
        static_cast<QWindowsFontDatabase *>(pfdb)->derefUniqueFont(m_uniqueFamilyName);
    }
}

#ifndef Q_CC_MINGW
typedef IDWriteLocalFontFileLoader QIdWriteLocalFontFileLoader;

static UUID uuidIdWriteLocalFontFileLoader()
{
    return __uuidof(IDWriteLocalFontFileLoader);
}
#else // !Q_CC_MINGW
DECLARE_INTERFACE_(QIdWriteLocalFontFileLoader, IDWriteFontFileLoader)
{
    STDMETHOD(GetFilePathLengthFromKey)(THIS_ void const *, UINT32, UINT32*) PURE;
    STDMETHOD(GetFilePathFromKey)(THIS_ void const *, UINT32, WCHAR *, UINT32) PURE;
    STDMETHOD(GetLastWriteTimeFromKey)(THIS_ void const *, UINT32, FILETIME *) PURE;
};

static UUID uuidIdWriteLocalFontFileLoader()
{
    static const UUID result = { 0xb2d9f3ec, 0xc9fe, 0x4a11, {0xa2, 0xec, 0xd8, 0x62, 0x8, 0xf7, 0xc0, 0xa2}};
    return result;
}
#endif // Q_CC_MINGW

QString QWindowsFontEngineDirectWrite::filenameFromFontFile(IDWriteFontFile *fontFile)
{
    IDWriteFontFileLoader *loader = nullptr;

    HRESULT hr = fontFile->GetLoader(&loader);
    if (FAILED(hr)) {
        qErrnoWarning("%s: GetLoader failed", __FUNCTION__);
        return QString();
    }

    QIdWriteLocalFontFileLoader *localLoader = nullptr;
    hr = loader->QueryInterface(uuidIdWriteLocalFontFileLoader(),
                                reinterpret_cast<void **>(&localLoader));

    const void *fontFileReferenceKey = nullptr;
    UINT32 fontFileReferenceKeySize = 0;
    if (SUCCEEDED(hr)) {
        hr = fontFile->GetReferenceKey(&fontFileReferenceKey,
                                       &fontFileReferenceKeySize);
        if (FAILED(hr))
            qErrnoWarning(hr, "%s: GetReferenceKey failed", __FUNCTION__);
    }

    UINT32 filePathLength = 0;
    if (SUCCEEDED(hr)) {
        hr = localLoader->GetFilePathLengthFromKey(fontFileReferenceKey,
                                                   fontFileReferenceKeySize,
                                                   &filePathLength);
        if (FAILED(hr))
            qErrnoWarning(hr, "GetFilePathLength failed", __FUNCTION__);
    }

    QString ret;
    if (SUCCEEDED(hr) && filePathLength > 0) {
        QVarLengthArray<wchar_t> filePath(filePathLength + 1);

        hr = localLoader->GetFilePathFromKey(fontFileReferenceKey,
                                             fontFileReferenceKeySize,
                                             filePath.data(),
                                             filePathLength + 1);
        if (FAILED(hr))
            qErrnoWarning(hr, "%s: GetFilePathFromKey failed", __FUNCTION__);
        else
            ret = QString::fromWCharArray(filePath.data());
    }

    if (localLoader != nullptr)
        localLoader->Release();

    if (loader != nullptr)
        loader->Release();
    return ret;
}

void QWindowsFontEngineDirectWrite::collectMetrics()
{
    DWRITE_FONT_METRICS metrics;

    m_directWriteFontFace->GetMetrics(&metrics);
    m_unitsPerEm = metrics.designUnitsPerEm;

    m_lineThickness = DESIGN_TO_LOGICAL(metrics.underlineThickness);
    m_ascent = DESIGN_TO_LOGICAL(metrics.ascent);
    m_capHeight = DESIGN_TO_LOGICAL(metrics.capHeight);
    m_descent = DESIGN_TO_LOGICAL(metrics.descent);
    m_xHeight = DESIGN_TO_LOGICAL(metrics.xHeight);
    m_lineGap = DESIGN_TO_LOGICAL(metrics.lineGap);
    m_underlinePosition = DESIGN_TO_LOGICAL(metrics.underlinePosition);

    IDWriteFontFile *fontFile = nullptr;
    UINT32 numberOfFiles = 1;
    if (SUCCEEDED(m_directWriteFontFace->GetFiles(&numberOfFiles, &fontFile))) {
        m_faceId.filename = QFile::encodeName(filenameFromFontFile(fontFile));
        fontFile->Release();
    }

    QByteArray table = getSfntTable(MAKE_TAG('h', 'h', 'e', 'a'));
    const int advanceWidthMaxLocation = 10;
    if (table.size() >= advanceWidthMaxLocation + int(sizeof(quint16))) {
        quint16 advanceWidthMax = qFromBigEndian<quint16>(table.constData() + advanceWidthMaxLocation);
        m_maxAdvanceWidth = DESIGN_TO_LOGICAL(advanceWidthMax);
    }
}

QFixed QWindowsFontEngineDirectWrite::underlinePosition() const
{
    if (m_underlinePosition > 0)
        return m_underlinePosition;
    else
        return QFontEngine::underlinePosition();
}

QFixed QWindowsFontEngineDirectWrite::lineThickness() const
{
    if (m_lineThickness > 0)
        return m_lineThickness;
    else
        return QFontEngine::lineThickness();
}

bool QWindowsFontEngineDirectWrite::getSfntTableData(uint tag, uchar *buffer, uint *length) const
{
    bool ret = false;

    const void *tableData = 0;
    UINT32 tableSize;
    void *tableContext = 0;
    BOOL exists;
    HRESULT hr = m_directWriteFontFace->TryGetFontTable(qbswap<quint32>(tag),
                                                        &tableData, &tableSize,
                                                        &tableContext, &exists);
    if (SUCCEEDED(hr)) {
        if (exists) {
            ret = true;
            if (buffer && *length >= tableSize)
                memcpy(buffer, tableData, tableSize);
            *length = tableSize;
            Q_ASSERT(int(*length) > 0);
        }
        m_directWriteFontFace->ReleaseFontTable(tableContext);
    } else {
        qErrnoWarning("%s: TryGetFontTable failed", __FUNCTION__);
    }

    return ret;
}

QFixed QWindowsFontEngineDirectWrite::emSquareSize() const
{
    if (m_unitsPerEm > 0)
        return m_unitsPerEm;
    else
        return QFontEngine::emSquareSize();
}

glyph_t QWindowsFontEngineDirectWrite::glyphIndex(uint ucs4) const
{
    UINT16 glyphIndex;

    HRESULT hr = m_directWriteFontFace->GetGlyphIndicesW(&ucs4, 1, &glyphIndex);
    if (FAILED(hr)) {
        qErrnoWarning("%s: glyphIndex failed", __FUNCTION__);
        glyphIndex = 0;
    }

    return glyphIndex;
}

bool QWindowsFontEngineDirectWrite::stringToCMap(const QChar *str, int len, QGlyphLayout *glyphs,
                                                 int *nglyphs, QFontEngine::ShaperFlags flags) const
{
    Q_ASSERT(glyphs->numGlyphs >= *nglyphs);
    if (*nglyphs < len) {
        *nglyphs = len;
        return false;
    }

    QVarLengthArray<UINT32> codePoints(len);
    int actualLength = 0;
    QStringIterator it(str, str + len);
    while (it.hasNext())
        codePoints[actualLength++] = it.next();

    QVarLengthArray<UINT16> glyphIndices(actualLength);
    HRESULT hr = m_directWriteFontFace->GetGlyphIndicesW(codePoints.data(), actualLength,
                                                         glyphIndices.data());
    if (FAILED(hr)) {
        qErrnoWarning("%s: GetGlyphIndicesW failed", __FUNCTION__);
        return false;
    }

    for (int i = 0; i < actualLength; ++i)
        glyphs->glyphs[i] = glyphIndices.at(i);

    *nglyphs = actualLength;
    glyphs->numGlyphs = actualLength;

    if (!(flags & GlyphIndicesOnly))
        recalcAdvances(glyphs, {});

    return true;
}

QFontEngine::FaceId QWindowsFontEngineDirectWrite::faceId() const
{
    return m_faceId;
}

void QWindowsFontEngineDirectWrite::recalcAdvances(QGlyphLayout *glyphs, QFontEngine::ShaperFlags flags) const
{
    QVarLengthArray<UINT16> glyphIndices(glyphs->numGlyphs);

    for(int i=0; i<glyphs->numGlyphs; i++)
        glyphIndices[i] = UINT16(glyphs->glyphs[i]);

    QVarLengthArray<DWRITE_GLYPH_METRICS> glyphMetrics(glyphIndices.size());
    int cached = 0;
    if (m_advanceCache) {
        while (cached < glyphIndices.size()
               && m_advanceCache->lookup(glyphIndices[cached], &glyphMetrics[cached].advanceWidth))
            ++cached;
    }
    // Only advanceWidth is used below. Keep the batched DirectWrite call
    // for misses, and never publish results from a failed call.
    HRESULT hr = S_OK;
    if (cached < glyphIndices.size()) {
        hr = m_directWriteFontFace->GetDesignGlyphMetrics(glyphIndices.data() + cached,
                                                          glyphIndices.size() - cached,
                                                          glyphMetrics.data() + cached);
        if (SUCCEEDED(hr) && m_advanceCache) {
            for (int i = cached; i < glyphIndices.size(); ++i)
                m_advanceCache->insert(glyphIndices[i], glyphMetrics[i].advanceWidth);
        }
    }
    if (SUCCEEDED(hr)) {
        qreal stretch = fontDef.stretch != QFont::AnyStretch ? fontDef.stretch / 100.0 : 1.0;
        if (m_adaptiveSmoothing && !m_masksOnly && m_unitsPerEm > 0) {
            // QFixed::fromReal truncates. Round to the nearest 1/64 pixel
            // instead so fractional advances don't drift left along a run.
            const qreal scale = 64 * stretch * fontDef.pixelSize / m_unitsPerEm;
            if (flags & QFontEngine::CorrectAdvanceRounding) {
                // Retain shaping and kerning. Carry discarded fractions along
                // the run so a glyph origin never crosses a quarter-pixel
                // boundary before its exact design position does.
                qreal remainder = 0;
#if defined(QT_USE_DIRECTWRITE2)
                QVarLengthArray<INT32> pairAdjustments;
                bool checkedPairs = false;
#endif
                for (int i = 0; i < glyphs->numGlyphs; ++i) {
                    if (glyphs->attributes[i].dontPrint || glyphs->advances[i] <= QFixed())
                        continue;
                    const qreal exact = glyphMetrics[i].advanceWidth * scale;
                    remainder += exact - qRound(exact);
#if defined(QT_USE_DIRECTWRITE2)
                    // Consult the design pair only when the shaper applied
                    // an adjustment. Never add a second kerning amount.
                    const int applied = glyphs->advances[i].value() - qRound(exact);
                    if (applied && i + 1 < glyphs->numGlyphs) {
                        if (!checkedPairs) {
                            checkedPairs = true;
                            IDWriteFontFace1 *face = nullptr;
                            if (SUCCEEDED(m_directWriteFontFace->QueryInterface(__uuidof(IDWriteFontFace1),
                                                                               reinterpret_cast<void **>(&face)))) {
                                pairAdjustments.resize(glyphIndices.size());
                                if (FAILED(face->GetKerningPairAdjustments(glyphIndices.size(), glyphIndices.constData(),
                                                                            pairAdjustments.data())))
                                    pairAdjustments.clear();
                                face->Release();
                            }
                        }
                        if (!pairAdjustments.isEmpty()) {
                            const qreal adjustment = pairAdjustments[i] * scale;
                            if (qAbs(adjustment - applied) <= 0.5)
                                remainder += adjustment - applied;
                        }
                    }
#endif
                    const int carry = qFloor(remainder);
                    glyphs->advances[i] += QFixed::fromFixed(carry);
                    remainder -= carry;
                }
                return;
            }
            for (int i = 0; i < glyphs->numGlyphs; ++i)
                glyphs->advances[i] = QFixed::fromFixed(qRound(glyphMetrics[i].advanceWidth * scale));
        } else {
            for (int i = 0; i < glyphs->numGlyphs; ++i)
                glyphs->advances[i] = DESIGN_TO_LOGICAL(glyphMetrics[i].advanceWidth * stretch);
        }
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
        if (fontDef.styleStrategy & QFont::ForceIntegerMetrics) {
QT_WARNING_POP
            for (int i = 0; i < glyphs->numGlyphs; ++i)
                glyphs->advances[i] = glyphs->advances[i].round();
        }
    } else {
        qErrnoWarning("%s: GetDesignGlyphMetrics failed", __FUNCTION__);
    }
}

void QWindowsFontEngineDirectWrite::addGlyphsToPath(glyph_t *glyphs, QFixedPoint *positions, int nglyphs,
                                             QPainterPath *path, QTextItem::RenderFlags flags)
{
    Q_UNUSED(flags);
    QVarLengthArray<UINT16> glyphIndices(nglyphs);
    QVarLengthArray<DWRITE_GLYPH_OFFSET> glyphOffsets(nglyphs);
    QVarLengthArray<FLOAT> glyphAdvances(nglyphs);

    for (int i=0; i<nglyphs; ++i) {
        glyphIndices[i] = glyphs[i];
        glyphOffsets[i].advanceOffset  = positions[i].x.toReal();
        glyphOffsets[i].ascenderOffset = -positions[i].y.toReal();
        glyphAdvances[i] = 0.0;
    }

    GeometrySink geometrySink(path);
    HRESULT hr = m_directWriteFontFace->GetGlyphRunOutline(
                fontDef.pixelSize,
                glyphIndices.data(),
                glyphAdvances.data(),
                glyphOffsets.data(),
                nglyphs,
                false,
                false,
                &geometrySink
                );

    if (FAILED(hr))
        qErrnoWarning("%s: GetGlyphRunOutline failed", __FUNCTION__);
}

glyph_metrics_t QWindowsFontEngineDirectWrite::boundingBox(const QGlyphLayout &glyphs)
{
    if (glyphs.numGlyphs == 0)
        return glyph_metrics_t();

QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    bool round = fontDef.styleStrategy & QFont::ForceIntegerMetrics;
QT_WARNING_POP

    QFixed w = 0;
    for (int i = 0; i < glyphs.numGlyphs; ++i) {
        w += round ? glyphs.effectiveAdvance(i).round() : glyphs.effectiveAdvance(i);

    }

    return glyph_metrics_t(0, -m_ascent, w - lastRightBearing(glyphs), m_ascent + m_descent, w, 0);
}

glyph_metrics_t QWindowsFontEngineDirectWrite::boundingBox(glyph_t g)
{
    UINT16 glyphIndex = g;

    DWRITE_GLYPH_METRICS glyphMetrics;
    HRESULT hr = m_directWriteFontFace->GetDesignGlyphMetrics(&glyphIndex, 1, &glyphMetrics);
    if (SUCCEEDED(hr)) {
        QFixed advanceWidth = DESIGN_TO_LOGICAL(glyphMetrics.advanceWidth);
        QFixed leftSideBearing = DESIGN_TO_LOGICAL(glyphMetrics.leftSideBearing);
        QFixed rightSideBearing = DESIGN_TO_LOGICAL(glyphMetrics.rightSideBearing);
        QFixed advanceHeight = DESIGN_TO_LOGICAL(glyphMetrics.advanceHeight);
        QFixed verticalOriginY = DESIGN_TO_LOGICAL(glyphMetrics.verticalOriginY);
        QFixed topSideBearing = DESIGN_TO_LOGICAL(glyphMetrics.topSideBearing);
        QFixed bottomSideBearing = DESIGN_TO_LOGICAL(glyphMetrics.bottomSideBearing);

QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
        if (fontDef.styleStrategy & QFont::ForceIntegerMetrics) {
QT_WARNING_POP
            advanceWidth = advanceWidth.round();
            advanceHeight = advanceHeight.round();
        }

        QFixed width = advanceWidth - leftSideBearing - rightSideBearing;
        QFixed height = advanceHeight - topSideBearing - bottomSideBearing;
        return glyph_metrics_t(leftSideBearing,
                               -verticalOriginY + topSideBearing,
                               width,
                               height,
                               advanceWidth,
                               0);
    } else {
        qErrnoWarning("%s: GetDesignGlyphMetrics failed", __FUNCTION__);
    }

    return glyph_metrics_t();
}

QFixed QWindowsFontEngineDirectWrite::ascent() const
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
            ? m_ascent.round()
            : m_ascent;
QT_WARNING_POP
}

QFixed QWindowsFontEngineDirectWrite::capHeight() const
{
    if (m_capHeight <= 0)
        return calculatedCapHeight();

QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
            ? m_capHeight.round()
            : m_capHeight;
QT_WARNING_POP
}

QFixed QWindowsFontEngineDirectWrite::descent() const
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
           ? m_descent.round()
           : m_descent;
QT_WARNING_POP
}

QFixed QWindowsFontEngineDirectWrite::leading() const
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
           ? m_lineGap.round()
           : m_lineGap;
QT_WARNING_POP
}

QFixed QWindowsFontEngineDirectWrite::xHeight() const
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
           ? m_xHeight.round()
           : m_xHeight;
QT_WARNING_POP
}

qreal QWindowsFontEngineDirectWrite::maxCharWidth() const
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    return fontDef.styleStrategy & QFont::ForceIntegerMetrics
           ? m_maxAdvanceWidth.round().toReal()
           : m_maxAdvanceWidth.toReal();
QT_WARNING_POP
}

QImage QWindowsFontEngineDirectWrite::alphaMapForGlyph(glyph_t glyph, QFixed subPixelPosition, const QTransform &t)
{
    QImage im = imageForGlyph(glyph, subPixelPosition, glyphMargin(Format_A8), t);

    QImage alphaMap(im.width(), im.height(), QImage::Format_Alpha8);

    for (int y=0; y<im.height(); ++y) {
        const uint *src = reinterpret_cast<const uint *>(im.constScanLine(y));
        uchar *dst = alphaMap.scanLine(y);
        for (int x=0; x<im.width(); ++x) {
            *dst = 255 - (m_fontEngineData->pow_gamma[qGray(0xffffffff - *src)] * 255. / 2047.);
            ++dst;
            ++src;
        }
    }

    return alphaMap;
}

QImage QWindowsFontEngineDirectWrite::alphaMapForGlyph(glyph_t glyph, QFixed subPixelPosition)
{
    return alphaMapForGlyph(glyph, subPixelPosition, QTransform());
}

bool QWindowsFontEngineDirectWrite::supportsSubPixelPositions() const
{
    return true;
}

QFixed QWindowsFontEngineDirectWrite::subPixelPositionForX(QFixed x) const
{
    if (!m_adaptiveSmoothing)
        return QFontEngine::subPixelPositionForX(x);
    // Round the fractional origin to the nearest quarter pixel. The raster
    // engine floors the integer part, so a carry becomes a 1px mask offset.
    const int fraction = (x - x.floor()).value();
    return QFixed::fromFixed(((fraction + 8) / 16) * 16);
}

// Keep the cache bounds and mask in sync, including fractional origins and scaling.
// The pointers in the DirectWrite run refer to storage owned by this object.
struct QWindowsFontEngineDirectWrite::GlyphRun
{
    Q_DISABLE_COPY_MOVE(GlyphRun)
    UINT16 index;
    FLOAT advance = 0;
    DWRITE_GLYPH_OFFSET offset = {};
    DWRITE_GLYPH_RUN run = {};
    DWRITE_MATRIX matrix = {};
    DWRITE_RENDERING_MODE rendering;
    DWRITE_MEASURING_MODE measuring = DWRITE_MEASURING_MODE_NATURAL;

    GlyphRun(const QWindowsFontEngineDirectWrite &engine, glyph_t glyph, QFixed x, const QTransform &t)
        : index(glyph)
    {
        run.fontFace = engine.m_directWriteFontFace;
        run.fontEmSize = engine.fontDef.pixelSize;
        run.glyphCount = 1;
        run.glyphIndices = &index;
        run.glyphAdvances = &advance;
        run.glyphOffsets = &offset;
        matrix.dx = x.toReal();
        matrix.m11 = t.m11();
        matrix.m12 = t.m12();
        matrix.m21 = t.m21();
        matrix.m22 = t.m22();

        auto hint = engine.renderingHint();
        if (engine.m_adaptiveSmoothing && !engine.m_masksOnly && t.type() <= QTransform::TxScale
                && matrix.m11 > 0 && matrix.m22 > 0) {
            // DirectWrite selects bitmap strikes and grid fitting from the em size.
            run.fontEmSize *= matrix.m22;
            matrix.m11 /= matrix.m22;
            matrix.m22 = 1;
            hint = engine.deviceHint(run.fontEmSize);
            if (hint == QFont::PreferFullHinting)
                measuring = DWRITE_MEASURING_MODE_GDI_CLASSIC;
        }
        rendering = hintingPreferenceToRenderingMode(hint);
    }

    // Keep origins on an integer grid. Per-glyph offsets preserve the
    // original subpixel phases without splitting the analysis into runs.
    static bool renderBatch(QFontEngine *base, const glyph_t *ids, const QFixed *phases,
                            const QTransform &transform, QWindowsGlyphBatch::Strip *strip,
                            QWindowsGlyphBatch::Convert convert, QRgb ink, bool reverse)
    {
        auto *engine = static_cast<QWindowsFontEngineDirectWrite *>(base);
        GlyphRun glyph(*engine, ids[0], QFixed(), transform);
        if (transform.type() > QTransform::TxScale || glyph.matrix.m11 != 1 || glyph.matrix.m22 != 1
                || glyph.run.fontEmSize < 9 || glyph.run.fontEmSize > 32
                || glyph.measuring != DWRITE_MEASURING_MODE_NATURAL)
            return false;

        constexpr int count = QWindowsGlyphBatch::Count;
        UINT16 indices[count];
        FLOAT advances[count];
        DWRITE_GLYPH_METRICS metrics[count];
        std::copy_n(ids, count, indices);
        if (FAILED(glyph.run.fontFace->GetDesignGlyphMetrics(indices, count, metrics)))
            return false;
        const qreal scale = glyph.run.fontEmSize / qreal(engine->m_unitsPerEm);
        qreal lo = 0, hi = 0;
        for (const auto &m : metrics) {
            lo = qMin(lo, m.leftSideBearing * scale);
            hi = qMax(hi, (qreal(m.advanceWidth) - m.rightSideBearing) * scale);
        }
        if (lo < -32 || hi > 64)
            return false;
        // Allow space for hinting, the subpixel origin and ClearType filtering.
        const int left = qFloor(lo) - 4;
        const int pitch = qCeil(hi) + 5 - left;
        std::fill_n(advances, count, FLOAT(pitch));
        glyph.run.glyphCount = count;
        glyph.run.glyphIndices = indices;
        glyph.run.glyphAdvances = advances;
        DWRITE_GLYPH_OFFSET offsets[count];
        for (int i = 0; i < count; ++i)
            offsets[i] = { FLOAT(phases[i].toReal()), 0 };
        glyph.run.glyphOffsets = offsets;

        IDWriteGlyphRunAnalysis *analysis = nullptr;
        if (FAILED(glyph.analyze(engine->m_fontEngineData->directWriteFactory, &analysis)))
            return false;
        const auto release = qScopeGuard([analysis] { analysis->Release(); });
        RECT rect;
        const int width = pitch * count;
        constexpr auto type = DWRITE_TEXTURE_CLEARTYPE_3x1;
        if (FAILED(analysis->GetAlphaTextureBounds(type, &rect))
                || rect.left < left || rect.right > left + width || rect.top < -96
                || rect.bottom > 96 || rect.bottom <= rect.top)
            return false;
        rect.left = left;
        rect.right = left + width;
        const int height = rect.bottom - rect.top;
        QVarLengthArray<BYTE, 16384> data(width * height * 3);
        memset(data.data(), 0, data.size());
        if (FAILED(analysis->CreateAlphaTexture(type, &rect, data.data(), data.size())))
            return false;

        int packedWidth = 0;
        for (int i = 0; i < count; ++i) {
            int start = pitch, end = 0;
            for (int y = 0; y < height; ++y) {
                const BYTE *src = data.constData() + (y * width + i * pitch) * 3;
                const auto blank = [src](int x) {
                    return !(src[3*x] | src[3*x + 1] | src[3*x + 2]);
                };
                int x = 0;
                while (x < start && blank(x))
                    ++x;
                start = x;
                x = pitch;
                while (x > end && blank(x - 1))
                    --x;
                end = x;
            }
            if (!start || end == pitch)
                return false;
            if (start >= end)
                continue;
            strip->bounds[i] = QRect(left + start, rect.top, end - start, height);
            packedWidth += end - start;
        }
        if (!packedWidth)
            return false;

        // Trim guard columns before allocating. The cache owns and evicts
        // the strip as a unit, including the bearings of empty glyphs.
        strip->image = QImage(packedWidth, height, QImage::Format_ARGB32);
        if (strip->image.isNull())
            return false;
        auto *dst = reinterpret_cast<QRgb *>(strip->image.bits());
        for (int i = 0; i < count; ++i) {
            const QRect rect = strip->bounds[i];
            if (rect.isEmpty())
                continue;
            const auto *src = data.constData() + (i * pitch + rect.x() - left) * 3;
            convert(dst, packedWidth, src, width * 3, rect.size(), ink, reverse);
            dst += rect.width();
        }
        return true;
    }

    HRESULT analyze(IDWriteFactory *factory, IDWriteGlyphRunAnalysis **result) const
    {
        return factory->CreateGlyphRunAnalysis(&run, 1.0f, &matrix, rendering, measuring, 0, 0, result);
    }
};

QImage QWindowsFontEngineDirectWrite::imageForGlyph(glyph_t t,
                                             QFixed subPixelPosition,
                                             int margin,
                                             const QTransform &originalTransform,
                                             const QColor &color,
                                             qreal phaseY)
{
    QTransform xform = originalTransform;
    if (fontDef.stretch != 100 && fontDef.stretch != QFont::AnyStretch)
        xform.scale(fontDef.stretch / 100.0, 1.0);

    GlyphRun glyph(*this, t, subPixelPosition, xform);
    glyph.matrix.dy = FLOAT(phaseY);
    IDWriteGlyphRunAnalysis *glyphAnalysis = nullptr;
    HRESULT hr = glyph.analyze(m_fontEngineData->directWriteFactory, &glyphAnalysis);

    if (SUCCEEDED(hr)) {
        const auto releaseAnalysis = qScopeGuard([glyphAnalysis] { glyphAnalysis->Release(); });
        RECT rect;
        if (FAILED(glyphAnalysis->GetAlphaTextureBounds(DWRITE_TEXTURE_CLEARTYPE_3x1, &rect))
                || rect.top == rect.bottom || rect.left == rect.right)
            return QImage();

        QRect boundingRect = QRect(QPoint(rect.left - margin,
                                          rect.top - margin),
                                   QPoint(rect.right + margin,
                                          rect.bottom + margin));


        const int width = boundingRect.width() - 1; // -1 due to Qt's off-by-one definition of a QRect
        const int height = boundingRect.height() - 1;

        QImage image;
#if defined(QT_USE_DIRECTWRITE2)
        HRESULT hr = DWRITE_E_NOCOLOR;
        IDWriteColorGlyphRunEnumerator *enumerator = 0;
        IDWriteFactory2 *factory2 = nullptr;
        const auto releaseColorResources = qScopeGuard([&] {
            if (enumerator)
                enumerator->Release();
            if (factory2)
                factory2->Release();
        });
        if (glyphFormat == QFontEngine::Format_ARGB
                && SUCCEEDED(m_fontEngineData->directWriteFactory->QueryInterface(__uuidof(IDWriteFactory2),
                                                                                  reinterpret_cast<void **>(&factory2)))) {
            hr = factory2->TranslateColorGlyphRun(0.0f,
                                                  0.0f,
                                                  &glyph.run,
                                                  NULL,
                                                  DWRITE_MEASURING_MODE_NATURAL,
                                                  NULL,
                                                  0,
                                                  &enumerator);
            image = QImage(width, height, QImage::Format_ARGB32_Premultiplied);
            image.fill(0);
        } else
#endif
        {
            image = QImage(width, height, QImage::Format_RGB32);
            if (image.isNull())
                return image;
        }

#if defined(QT_USE_DIRECTWRITE2)
        BOOL ok = true;

        if (SUCCEEDED(hr)) {
            while (SUCCEEDED(hr) && ok) {
                hr = enumerator->MoveNext(&ok);
                if (FAILED(hr)) {
                    qErrnoWarning(hr, "%s: IDWriteColorGlyphRunEnumerator::MoveNext failed", __FUNCTION__);
                    break;
                }
                if (!ok)
                    break;
                const DWRITE_COLOR_GLYPH_RUN *colorGlyphRun = 0;
                hr = enumerator->GetCurrentRun(&colorGlyphRun);
                if (FAILED(hr)) { // No colored runs, only outline
                    qErrnoWarning(hr, "%s: IDWriteColorGlyphRunEnumerator::GetCurrentRun failed", __FUNCTION__);
                    break;
                }

                IDWriteGlyphRunAnalysis *colorGlyphsAnalysis = NULL;
                hr = m_fontEngineData->directWriteFactory->CreateGlyphRunAnalysis(
                            &colorGlyphRun->glyphRun,
                            1.0f,
                            &glyph.matrix,
                            glyph.rendering,
                            DWRITE_MEASURING_MODE_NATURAL,
                            0.0, 0.0,
                            &colorGlyphsAnalysis
                            );
                if (FAILED(hr)) {
                    qErrnoWarning(hr, "%s: CreateGlyphRunAnalysis failed for color run", __FUNCTION__);
                    break;
                }

                float r, g, b, a;
                if (colorGlyphRun->paletteIndex == 0xFFFF) {
                    r = float(color.redF());
                    g = float(color.greenF());
                    b = float(color.blueF());
                    a = float(color.alphaF());
                } else {
                    r = qBound(0.0f, colorGlyphRun->runColor.r, 1.0f);
                    g = qBound(0.0f, colorGlyphRun->runColor.g, 1.0f);
                    b = qBound(0.0f, colorGlyphRun->runColor.b, 1.0f);
                    a = qBound(0.0f, colorGlyphRun->runColor.a, 1.0f);
                }

                if (!qFuzzyIsNull(a)) {
                    renderGlyphRun(&image,
                                   r,
                                   g,
                                   b,
                                   a,
                                   colorGlyphsAnalysis,
                                   boundingRect);
                }
                colorGlyphsAnalysis->Release();
            }
        } else
#endif
        {
            float r, g, b, a;
            if (glyphFormat == QFontEngine::Format_ARGB) {
                r = float(color.redF());
                g = float(color.greenF());
                b = float(color.blueF());
                a = float(color.alphaF());
            } else {
                r = g = b = a = 0.0;
            }

            renderGlyphRun(&image,
                           r,
                           g,
                           b,
                           a,
                           glyphAnalysis,
                           boundingRect);
        }

        // Report the bearings from this analysis so the CPU mask cache
        // doesn't have to query DirectWrite a second time for the bounds.
        if (m_adaptiveSmoothing && image.format() == QImage::Format_RGB32)
            image.setOffset(boundingRect.topLeft());
        return image;
    } else {
        qErrnoWarning(hr, "%s: CreateGlyphRunAnalysis failed", __FUNCTION__);
        return QImage();
    }
}


void QWindowsFontEngineDirectWrite::renderGlyphRun(QImage *destination,
                                                   float r,
                                                   float g,
                                                   float b,
                                                   float a,
                                                   IDWriteGlyphRunAnalysis *glyphAnalysis,
                                                   const QRect &boundingRect)
{
    const int width = destination->width();
    const int height = destination->height();

    r *= 255.0;
    g *= 255.0;
    b *= 255.0;

    if (width > 0 && height > 0 && width <= INT_MAX / 3 / height) {
        const int size = width * height * 3;
        RECT rect;
        rect.left = boundingRect.left();
        rect.top = boundingRect.top();
        rect.right = boundingRect.right();
        rect.bottom = boundingRect.bottom();

        // For RGB32 the packed triples fit at the end of the destination.
        // Expanding forwards consumes each sample before it can be overwritten.
        const bool color = destination->hasAlphaChannel();
        QVarLengthArray<BYTE, 1024> alphaValueArray(color ? size : 0);
        BYTE *alphaValues = color ? alphaValueArray.data() : destination->bits() + width * height;
        memset(alphaValues, 0, size);

        HRESULT hr = glyphAnalysis->CreateAlphaTexture(DWRITE_TEXTURE_CLEARTYPE_3x1,
                                                       &rect,
                                                       alphaValues,
                                                       size);
        if (SUCCEEDED(hr)) {
            if (color) {
                for (int y = 0; y < height; ++y) {
                    uint *dest = reinterpret_cast<uint *>(destination->scanLine(y));
                    BYTE *src = alphaValues + width * 3 * y;

                    for (int x = 0; x < width; ++x) {
                        float redAlpha = a * *src++ / 255.0;
                        float greenAlpha = a * *src++ / 255.0;
                        float blueAlpha = a * *src++ / 255.0;
                        float averageAlpha = (redAlpha + greenAlpha + blueAlpha) / 3.0;

                        QRgb currentRgb = dest[x];
                        dest[x] = qRgba(qRound(qRed(currentRgb) * (1.0 - averageAlpha) + averageAlpha * r),
                                        qRound(qGreen(currentRgb) * (1.0 - averageAlpha) + averageAlpha * g),
                                        qRound(qBlue(currentRgb) * (1.0 - averageAlpha) + averageAlpha * b),
                                        qRound(qAlpha(currentRgb) * (1.0 - averageAlpha) + averageAlpha * 255));
                    }
                }

            } else {
                auto *pixels = reinterpret_cast<uint *>(destination->bits());
                for (int i = 0; i < width * height; ++i, alphaValues += 3)
                    pixels[i] = (alphaValues[0] << 16) | (alphaValues[1] << 8) | alphaValues[2];
            }
        } else {
            if (!color)
                destination->fill(0xffffffff);
            qErrnoWarning("%s: CreateAlphaTexture failed", __FUNCTION__);
        }
    } else {
        if (!destination->hasAlphaChannel())
            destination->fill(0xffffffff);
        qWarning("%s: Invalid glyph bounds", __FUNCTION__);
    }
}

void QWindowsFontEngineDirectWrite::enableAdaptiveSmoothing(bool masksOnly)
{
QT_WARNING_PUSH
QT_WARNING_DISABLE_DEPRECATED
    if (fontDef.styleStrategy & QFont::ForceIntegerMetrics)
        return;
QT_WARNING_POP
    m_adaptiveSmoothing = true;
    m_masksOnly = masksOnly;
    if (!masksOnly && m_unitsPerEm > 0 && !m_advanceCache)
        m_advanceCache.reset(new AdvanceCache);
    m_subPixelPositionCount = 4;
    QVariantMap features;
    features.insert(QStringLiteral("rawTextCoverage"), true);
    features.insert(QStringLiteral("positionedTextCoverage"), true);
    features.insert(QStringLiteral("subpixelYCoverage"), true);
    // Raw A32 masks use only immutable face data and a per-call DirectWrite analysis.
    features.insert(QStringLiteral("parallelTextCoverage"), true);
    // Use design advances and legacy kerning only for unstretched faces.
    // Repeat for resized clones, whose design-to-pixel scale is different.
    if (m_unitsPerEm > 0 && fontDef.pixelSize > 0 && fontDef.pixelSize <= m_unitsPerEm
            && (fontDef.stretch == QFont::AnyStretch || fontDef.stretch == QFont::Unstretched)) {
        // System faces can reuse DirectWrite's cached outlines. Additional
        // workers mostly contend on this path. Private faces still need
        // enough parallelism to rasterize every outline from scratch.
        static QWindowsGlyphBatch systemBatch = { GlyphRun::renderBatch, 2 };
        static QWindowsGlyphBatch privateBatch = { GlyphRun::renderBatch, 7 };
        if (glyphFormat != Format_ARGB) {
            auto *batch = masksOnly ? &privateBatch : &systemBatch;
            features.insert(QWindowsGlyphBatch::key(), QVariant::fromValue(static_cast<void *>(batch)));
        }
        if (!masksOnly) {
            static const bool carryFractions = qgetenv("PIXPIN_QT_FONT_ADVANCES") != "rounded";
            if (carryFractions)
                features.insert(QStringLiteral("correctAdvanceRounding"), true);
            loadKerningPairs(QFixed::fromReal(m_unitsPerEm / fontDef.pixelSize));
        }
    }

    setUserData(features);
    if (masksOnly)
        return;

    m_gasp = getSfntTable(MAKE_TAG('g', 'a', 's', 'p'));
    // TrueType maxp v1 records the maximum glyph instruction length at offset 26.
    const QByteArray maxp = getSfntTable(MAKE_TAG('m', 'a', 'x', 'p'));
    m_hasBytecode = maxp.size() >= 32 && qFromBigEndian<quint32>(maxp.constData()) == 0x00010000
            && qFromBigEndian<quint16>(maxp.constData() + 26) != 0;

    // OpenType EBLC v2 has one 48-byte bitmapSize record per strike.
    // Ignore sparse icon strikes and non-square pixels, as in Skia's DW scaler.
    const QByteArray eblc = getSfntTable(MAKE_TAG('E', 'B', 'L', 'C'));
    if (eblc.size() >= 8 && qFromBigEndian<quint32>(eblc.constData()) == 0x00020000) {
        const quint32 count = qFromBigEndian<quint32>(eblc.constData() + 4);
        if (count <= quint32((eblc.size() - 8) / 48)) {
            const char *record = eblc.constData() + 8;
            for (quint32 i = 0; i < count; ++i, record += 48) {
                const int first = qFromBigEndian<quint16>(record + 40);
                const int last = qFromBigEndian<quint16>(record + 42);
                if (last >= first + 3 && record[44] == record[45])
                    m_bitmapSizes.append(record[45]);
            }
        }
    }
    m_renderingHint = deviceHint(fontDef.pixelSize);
    if (m_renderingHint == QFont::PreferFullHinting)
        m_renderingHint = QFont::PreferNoHinting; // Do not rotate or mirror bitmap strikes.
}

QFont::HintingPreference QWindowsFontEngineDirectWrite::deviceHint(qreal pixelSize) const
{
    if (pixelSize > 65535)
        return QFont::PreferNoHinting;
    const int ppem = qRound(pixelSize);
    const int strike = qRound(pixelSize * 64) / 64;
    if (strike > 0 && strike < 256 && m_bitmapSizes.contains(char(strike)))
        return QFont::PreferFullHinting;

    // Select smoothing at the actual device size, not the layout font size.
    if (m_gasp.size() >= 4 && qFromBigEndian<quint16>(m_gasp.constData()) == 1) {
        const int count = qFromBigEndian<quint16>(m_gasp.constData() + 2);
        if (count <= (m_gasp.size() - 4) / 4) {
            const char *range = m_gasp.constData() + 4;
            for (int i = 0; i < count; ++i, range += 4) {
                if (ppem <= qFromBigEndian<quint16>(range)) {
                    constexpr quint16 symmetricSmoothing = 0x0008;
                    return (qFromBigEndian<quint16>(range + 2) & symmetricSmoothing)
                            ? QFont::PreferNoHinting : QFont::PreferVerticalHinting;
                }
            }
        }
    }
    return pixelSize > 20 || !m_hasBytecode ? QFont::PreferNoHinting : QFont::PreferVerticalHinting;
}

// Resolve the optional raster extension once, keeping this plugin usable
// with an unmodified QtGui. Other glyph consumers retain ordinary grayscale.
enum class Ink { Default, Light, Dark, Raw, Direct };

static Ink currentInk()
{
    using Query = bool (*)();
#ifdef QT_DEBUG
    static const HMODULE gui = GetModuleHandleW(L"Qt5Guid.dll");
#else
    static const HMODULE gui = GetModuleHandleW(L"Qt5Gui.dll");
#endif
    static const auto light = gui ? reinterpret_cast<Query>(GetProcAddress(gui, "qt_pixpin_fillingLightInkCache")) : nullptr;
    static const auto dark = gui ? reinterpret_cast<Query>(GetProcAddress(gui, "qt_pixpin_fillingDarkInkCache")) : nullptr;
    static const auto raw = gui ? reinterpret_cast<Query>(GetProcAddress(gui, "qt_pixpin_fillingRawInkCache")) : nullptr;
    static const auto direct = gui ? reinterpret_cast<Query>(GetProcAddress(gui, "qt_pixpin_directTextMask")) : nullptr;
    if (direct && direct())
        return Ink::Direct;
    if (raw && raw())
        return Ink::Raw;
    if (light && light())
        return Ink::Light;
    return dark && dark() ? Ink::Dark : Ink::Default;
}

class InkCoverage
{
public:
    explicit InkCoverage(Ink ink)
    {
        // Match the outer levels of WindowsTextCoverage. Encode each
        // DirectWrite sample before combining the three channels.
        for (int i = 0; i <= 255; ++i) {
            const qreal a = i / 255.0;
            const qreal coverage = ink == Ink::Light ? qPow(a, 1.0 / 2.2)
                                                     : 1 - qPow(1 - a, 2.0 / 2.2);
            encoded[i] = qRound(255 * coverage);
        }
        // At low coverage a single step in the cached mask spans many
        // display levels. Round to the nearest displayed value instead of
        // rounding in linear space. Allow one level for 8-bit compositing.
        int coverage = 0;
        for (int i = 0; i <= 255; ++i) {
            const int target = ink == Ink::Light ? qMin(255, i + 1) : i;
            while (coverage < 255 && encoded[coverage] + encoded[coverage + 1] <= 2 * target)
                ++coverage;
            linear[i] = uchar(coverage);
        }
    }

    int gray(int r, int g, int b) const
    {
        // Rec. 709 luma weights rounded to 8-bit fixed point.
        return linear[(54 * encoded[r] + 183 * encoded[g] + 19 * encoded[b] + 128) >> 8];
    }

private:
    uchar encoded[256];
    uchar linear[256];
};

QImage QWindowsFontEngineDirectWrite::alphaRGBMapForGlyph(glyph_t t,
                                                          QFixed subPixelPosition,
                                                          const QTransform &xform)
{
    // Only texture atlases need padding. A standalone mask uses the exact
    // bounds and origin returned by its own DirectWrite analysis.
    const Ink ink = m_adaptiveSmoothing ? currentInk() : Ink::Default;
    if (ink == Ink::Direct)
        return imageForGlyph(t, subPixelPosition, 0, xform, QColor(),
                             xform.type() == QTransform::TxRotate ? xform.dy() : 0);

    QImage mask = imageForGlyph(t,
                                subPixelPosition,
                                glyphMargin(QFontEngine::Format_A32),
                                xform);

    // QRawFont::alphaMapForGlyph(SubPixelAntialiasing) exposes the
    // original LCD channels. Only painter-owned masks need ink transfer.
    if (m_masksOnly && ink == Ink::Default) {
        mask.setOffset(QPoint());
        return mask;
    }

    static const bool keepLcd = qgetenv("PIXPIN_QT_FONT_BOLD") == "lcd";
    const bool bold = fontDef.weight >= QFont::DemiBold;
    const bool grayscale = fontDef.styleStrategy & QFont::NoSubpixelAntialias;
    if (m_adaptiveSmoothing && (grayscale || !bold || !keepLcd) && mask.format() == QImage::Format_RGB32) {
        static const InkCoverage light(Ink::Light);
        static const InkCoverage dark(Ink::Dark);
        if (ink == Ink::Raw)
            return mask;
        const InkCoverage *curve = ink == Ink::Light ? &light : ink == Ink::Dark ? &dark : nullptr;
        // Preserve coverage before gamma correction, once per cached glyph.
        for (int y = 0; y < mask.height(); ++y) {
            QRgb *line = reinterpret_cast<QRgb *>(mask.scanLine(y));
            for (int x = 0; x < mask.width(); ++x) {
                const QRgb pixel = line[x];
                const int r = qRed(pixel), g = qGreen(pixel), b = qBlue(pixel);
                if (r == g && g == b)
                    continue;
                const int gray = curve ? curve->gray(r, g, b) : (r + g + b + 1) / 3;
                line[x] = qRgb(gray, gray, gray);
            }
        }
    }

    return mask.depth() == 32
           ? mask
           : mask.convertToFormat(QImage::Format_RGB32);
}

QFontEngine *QWindowsFontEngineDirectWrite::cloneWithSize(qreal pixelSize) const
{
    QWindowsFontEngineDirectWrite *fontEngine = new QWindowsFontEngineDirectWrite(m_directWriteFontFace,
                                                                                  pixelSize,
                                                                                  m_fontEngineData);

    fontEngine->fontDef = fontDef;
    fontEngine->fontDef.pixelSize = pixelSize;
    fontEngine->m_renderingHint = m_renderingHint;
    if (m_adaptiveSmoothing)
        fontEngine->enableAdaptiveSmoothing(m_masksOnly);
    if (!m_uniqueFamilyName.isEmpty()) {
        fontEngine->setUniqueFamilyName(m_uniqueFamilyName);
        QPlatformFontDatabase *pfdb = QGuiApplicationPrivate::platformIntegration()->fontDatabase();
        static_cast<QWindowsFontDatabase *>(pfdb)->refUniqueFont(m_uniqueFamilyName);
    }

    return fontEngine;
}

Qt::HANDLE QWindowsFontEngineDirectWrite::handle() const
{
    return m_directWriteFontFace;
}

void QWindowsFontEngineDirectWrite::initFontInfo(const QFontDef &request,
                                                 int dpi)
{
    fontDef = request;

    if (fontDef.pointSize < 0)
        fontDef.pointSize = fontDef.pixelSize * 72. / dpi;
    else if (fontDef.pixelSize == -1)
        fontDef.pixelSize = qRound(fontDef.pointSize * dpi / 72.);
}

QString QWindowsFontEngineDirectWrite::fontNameSubstitute(const QString &familyName)
{
    const QString substitute =
        QWinRegistryKey(HKEY_LOCAL_MACHINE,
                        LR"(Software\Microsoft\Windows NT\CurrentVersion\FontSubstitutes)")
        .stringValue(familyName);
    return substitute.isEmpty() ? familyName : substitute;
}

glyph_metrics_t QWindowsFontEngineDirectWrite::alphaMapBoundingBox(glyph_t glyph,
                                                                   QFixed subPixelPosition,
                                                                   const QTransform &originalTransform,
                                                                   GlyphFormat format)
{
    QTransform matrix = originalTransform;
    if (fontDef.stretch != 100 && fontDef.stretch != QFont::AnyStretch)
        matrix.scale(fontDef.stretch / 100.0, 1.0);

    glyph_metrics_t bbox = QFontEngine::boundingBox(glyph, matrix); // To get transformed advance

    const GlyphRun run(*this, glyph, subPixelPosition, matrix);
    IDWriteGlyphRunAnalysis *glyphAnalysis = nullptr;
    if (SUCCEEDED(run.analyze(m_fontEngineData->directWriteFactory, &glyphAnalysis))) {
        RECT rect = {};
        const HRESULT hr = glyphAnalysis->GetAlphaTextureBounds(DWRITE_TEXTURE_CLEARTYPE_3x1, &rect);
        glyphAnalysis->Release();
        if (FAILED(hr))
            return glyph_metrics_t();

        int margin = glyphMargin(format);

        if (rect.left == rect.right || rect.top == rect.bottom)
            return glyph_metrics_t();

        return glyph_metrics_t(rect.left,
                               rect.top,
                               rect.right - rect.left + margin * 2,
                               rect.bottom - rect.top + margin * 2,
                               bbox.xoff, bbox.yoff);
    } else {
        return glyph_metrics_t();
    }
}

QImage QWindowsFontEngineDirectWrite::bitmapForGlyph(glyph_t glyph, QFixed subPixelPosition, const QTransform &t, const QColor &color)
{
    return imageForGlyph(glyph, subPixelPosition, glyphMargin(QFontEngine::Format_ARGB), t, color);
}

QT_END_NAMESPACE

#endif // QT_NO_DIRECTWRITE
