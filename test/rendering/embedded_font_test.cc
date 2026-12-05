// Fix 16 regression. WebKit loads a book-embedded font as QRawFont(fontData). The platform
// plugin creates its engine with a PLT call to QFontEngineFT::init(..., Format_None, fontData),
// as libkobo does on the device. This program defines that symbol and QFontEngineFT::loadGlyph,
// so the plugin's PLT calls reach the production format rule and a counter before the originals.
#include "../../src/embedded_font.h"
#include "qt_runtime.h"
#include <QtGui/QFontDatabase>
#include <QtGui/QGlyphRun>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QPainter>
#include <QtGui/QRawFont>
#include <QtGui/QTextLayout>
#include <QtCore/QFile>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <dlfcn.h>
#include <link.h>
#include <cstring>
#include <vector>

static void check(bool condition, const char *message)
{
    if (!condition) qFatal("FAIL: %s", message);
}

// The original definitions live in the platform plugin, which Qt loads with local scope.
static void *plugin_symbol(const char *name)
{
    struct Lookup { const char *name; void *symbol; } lookup = {name, nullptr};
    dl_iterate_phdr([](dl_phdr_info *info, size_t, void *data) {
        Lookup *lookup = static_cast<Lookup *>(data);
        if (!info->dlpi_name || !strstr(info->dlpi_name, "/platforms/libq")) return 0;
        if (void *handle = dlopen(info->dlpi_name, RTLD_LAZY | RTLD_NOLOAD)) {
            lookup->symbol = dlsym(handle, lookup->name);
            dlclose(handle);
        }
        return lookup->symbol ? 1 : 0;
    }, &lookup);
    if (!lookup.symbol) qFatal("FAIL: the platform plugin does not export %s", name);
    return lookup.symbol;
}

struct InitCall { QFontEngine::GlyphFormat requested, used; bool fromData; };
static bool fixEnabled;
static std::vector<InitCall> initCalls;

extern "C" __attribute__((visibility("default")))
bool ntf_test_init(void *self, void *faceId, bool antialias, QFontEngine::GlyphFormat format,
                   const QByteArray &fontData)
    __asm__("_ZN13QFontEngineFT4initEN11QFontEngine6FaceIdEbNS0_11GlyphFormatERK10QByteArray");
bool ntf_test_init(void *self, void *faceId, bool antialias, QFontEngine::GlyphFormat format,
                   const QByteArray &fontData)
{
    typedef bool (*Init)(void *, void *, bool, QFontEngine::GlyphFormat, const QByteArray &);
    static Init original = (Init)plugin_symbol(
        "_ZN13QFontEngineFT4initEN11QFontEngine6FaceIdEbNS0_11GlyphFormatERK10QByteArray");
    const QFontEngine::GlyphFormat used = ntf_embedded_font_format(fixEnabled, antialias, format);
    initCalls.push_back({format, used, !fontData.isEmpty()});
    return original(self, faceId, antialias, used, fontData);
}

// QFixed is a single int, so it travels in a core register like one.
static int metricReloads;
static int replacedGlyphs;
static QHash<unsigned, void *> drawnGlyph;
extern "C" __attribute__((visibility("default")))
void *ntf_test_load_glyph(const void *self, void *set, unsigned glyph, int subPixel,
                          QFontEngine::GlyphFormat format, bool metricsOnly)
    __asm__("_ZNK13QFontEngineFT9loadGlyphEPNS_9QGlyphSetEj6QFixedN11QFontEngine11GlyphFormatEb");
void *ntf_test_load_glyph(const void *self, void *set, unsigned glyph, int subPixel,
                          QFontEngine::GlyphFormat format, bool metricsOnly)
{
    typedef void *(*Load)(const void *, void *, unsigned, int, QFontEngine::GlyphFormat, bool);
    static Load original = (Load)plugin_symbol(
        "_ZNK13QFontEngineFT9loadGlyphEPNS_9QGlyphSetEj6QFixedN11QFontEngine11GlyphFormatEb");
    void *entry = original(self, set, glyph, subPixel, format, metricsOnly);
    if (metricsOnly) {
        ++metricReloads;
    } else {
        // A cache hit returns the entry drawn last time. A new one means the bitmap was replaced.
        if (drawnGlyph.contains(glyph) && drawnGlyph.value(glyph) != entry) ++replacedGlyphs;
        drawnGlyph.insert(glyph, entry);
    }
    return entry;
}

struct Paint {
    QVector<quint32> glyphs;
    QVector<QPointF> positions;
    QImage pixels;
    bool operator==(const Paint &other) const {
        return glyphs == other.glyphs && positions == other.positions && pixels == other.pixels;
    }
};

static const QString sample = QStringLiteral(
    "Sphinx of black quartz, judge my vow. The quick brown fox jumps over the lazy dog; fi fl ffi, 1234567890.");

// One paint as WebKit's text path makes it: shape the run with the raw font, then draw its glyphs.
static Paint paint(const QRawFont &font)
{
    QTextLayout layout(sample);
    layout.setRawFont(font);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    check(line.isValid(), "no text line");
    line.setLineWidth(4000);
    layout.endLayout();
    Paint result;
    result.pixels = QImage(2000, 48, QImage::Format_ARGB32_Premultiplied);
    result.pixels.fill(Qt::white);
    QPainter painter(&result.pixels);
    for (const QGlyphRun &run : layout.glyphRuns()) {
        result.glyphs += run.glyphIndexes();
        result.positions += run.positions();
        painter.drawGlyphRun(QPointF(4, 4), run);
    }
    return result;
}

// Create the engine the way WebKit's @font-face loader does, then paint the same run repeatedly.
static Paint embedded_font_paints(const QByteArray &data, qreal size, bool enabled, int *reloads,
                                  int *replaced, int *distinct)
{
    fixEnabled = enabled;
    initCalls.clear();
    QRawFont font(data, 0, QFont::PreferDefaultHinting);
    check(font.isValid(), "embedded font did not load");
    font.setPixelSize(size);
    check(initCalls.size() == 1 && initCalls[0].fromData, "expected one engine from font data");
    check(initCalls[0].requested == QFontEngine::Format_None, "font data engine was not Format_None");
    check(initCalls[0].used == (enabled ? QFontEngine::Format_A8 : QFontEngine::Format_None),
          "font data engine received the wrong format");
    Paint first = paint(font);
    QSet<quint32> unique;
    for (quint32 glyph : first.glyphs) unique.insert(glyph);
    *distinct = unique.size();
    *reloads = *replaced = 0;
    for (int i = 0; i < 3; ++i) {
        metricReloads = replacedGlyphs = 0;
        check(paint(font) == first, "a repeated paint changed glyphs, positions, or pixels");
        // Every repeat must behave the same; record the per-paint counts.
        if (i) check(metricReloads == *reloads && replacedGlyphs == *replaced, "repeated paints differ");
        *reloads = metricReloads;
        *replaced = replacedGlyphs;
    }
    return first;
}

int main(int argc, char **argv)
{
    check(argc == 2, "supply the fixture font directory");
    bool ng = qgetenv("QT_HARFBUZZ") == "ng";
    ntf_test_select_shaper(ng);
    QGuiApplication app(argc, argv);
    check(qVersion() == QStringLiteral("5.2.1"), "use the pinned Qt 5.2.1 runtime");

    // Only an antialiased Format_None request changes; a disabled fix changes nothing.
    using F = QFontEngine;
    check(ntf_embedded_font_format(true, true, F::Format_None) == F::Format_A8, "Format_None kept");
    check(ntf_embedded_font_format(false, true, F::Format_None) == F::Format_None, "disabled fix changed format");
    check(ntf_embedded_font_format(true, false, F::Format_None) == F::Format_None, "monochrome request changed");
    for (F::GlyphFormat format : {F::Format_Mono, F::Format_A8, F::Format_A32, F::Format_ARGB})
        check(ntf_embedded_font_format(true, true, format) == format, "explicit format changed");

    const QString path = QString::fromLocal8Bit(argv[1]) + QStringLiteral("/Vollkorn-Regular.ttf");
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "fixture font is missing");
    const QByteArray data = file.readAll();

    for (qreal size : {18.0, 24.0, 31.0}) {
        int stockReloads, stockReplaced, fixedReloads, fixedReplaced, distinct;
        Paint stock = embedded_font_paints(data, size, false, &stockReloads, &stockReplaced, &distinct);
        Paint fixed = embedded_font_paints(data, size, true, &fixedReloads, &fixedReplaced, &distinct);
        // The defect: every repaint measures each distinct glyph again and replaces its bitmap.
        check(stockReloads == distinct && stockReplaced > 0, "stock engine kept its glyph cache");
        check(fixedReloads == 0 && fixedReplaced == 0, "fixed engine reloaded glyphs on a repaint");

        // The fixed engine must match an installed copy of the same font, which Qt creates with
        // Format_A8 and which the rule must pass through unchanged.
        fixEnabled = true;
        initCalls.clear();
        const int id = QFontDatabase::addApplicationFont(path);
        check(id >= 0, "installed font did not load");
        QFont installed(QFontDatabase::applicationFontFamilies(id).value(0));
        installed.setPixelSize(int(size));
        Paint reference = paint(QRawFont::fromFont(installed));
        check(!initCalls.empty(), "installed font did not create an engine");
        for (const InitCall &call : initCalls)
            check(!call.fromData && call.requested == QFontEngine::Format_A8
                  && call.used == QFontEngine::Format_A8, "installed font format changed");
        check(fixed == reference, "fixed embedded font differs from the installed font");
        QFontDatabase::removeApplicationFont(id);

        int moved = 0;
        for (int i = 0; i < stock.positions.size(); ++i) moved += stock.positions[i] != fixed.positions[i];
        qDebug("embedded font %gpx: %d distinct glyphs, stock reloads %d and replaces %d per repaint, "
               "fixed 0; %d of %d stock glyph positions differ from the installed font",
               size, distinct, stockReloads, stockReplaced, moved, stock.positions.size());
    }
    qDebug("PASS: embedded-font glyph cache, format rule, repaint stability, and installed-font parity, %s shaper",
           ng ? "NG" : "stock");
    return 0;
}
