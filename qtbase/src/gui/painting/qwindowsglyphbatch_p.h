#ifndef QWINDOWSGLYPHBATCH_P_H
#define QWINDOWSGLYPHBATCH_P_H

#include <QtGui/private/qfontengine_p.h>

QT_BEGIN_NAMESPACE

// Private, optional QtGui / Windows platform plugin interface. Bump the
// capability key on ABI changes. Engines without it use individual masks.
struct QWindowsGlyphBatch
{
    enum { Count = 16 };
    static QString key() { return QStringLiteral("windowsGlyphBatchV4"); }

    // QtGui supplies the transfer function, so the plugin can write final
    // masks directly from DirectWrite's interleaved 3-byte coverage.
    struct Strip {
        QImage image;
        QRect bounds[Count];
    };
    using Convert = void (*)(QRgb *, int, const uchar *, int, QSize, QRgb, bool);
    static void convert(QRgb *, int, const uchar *, int, QSize, QRgb, bool);
    bool (*render)(QFontEngine *, const glyph_t *, const QFixed *, const QTransform &,
                   Strip *, Convert, QRgb, bool);
    int workerLimit;
};

QT_END_NAMESPACE

#endif
