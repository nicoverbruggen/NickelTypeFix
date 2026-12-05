#ifndef NTF_EMBEDDED_FONT_H
#define NTF_EMBEDDED_FONT_H

#include <private/qfontengine_p.h>

// FIX 16 — glyph cache for book-embedded fonts. WebKit loads an @font-face font as a QRawFont,
// whose engine Kobo's font database initialises with Format_None. Installed fonts get Format_A8.
// With Format_None, recalcAdvances measures each glyph in a different format from the one painted,
// and each glyph has one cache slot, so every paint loads every glyph again. Request the format
// installed fonts already use. Only an antialiased Format_None request changes.
static inline QFontEngine::GlyphFormat ntf_embedded_font_format(bool enabled, bool antialias,
                                                                QFontEngine::GlyphFormat format) {
    if (enabled && antialias && format == QFontEngine::Format_None)
        return QFontEngine::Format_A8;
    return format;
}

#endif
