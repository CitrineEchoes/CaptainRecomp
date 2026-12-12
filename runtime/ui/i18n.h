// The menu's own text in other languages (runtime/ui/i18n.mm): tr("English") is the text in the menu's language, or
// the English itself when there's no translation (or the menu is in English). Translations: lang/<code>.txt next to the
// app (runtime/ui/lang/ in a checkout), one per line, "English<TAB>translation", "\n" for line breaks.
// CTOAD_I18N_DUMP=<file>: every text asked for is appended there once (to see what a translation needs).
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
const char *tr(const char *en);
// tr() for a printf format (#162: translate the format, not the finished text, so a translation can place the values
// where its language needs them): the translation only when its conversions are the English's, in the same order -
// a translation file with a wrong one can't crash the menu
const char *tr_fmt(const char *en);
// the menu's language code ("en", "ko"), from the setting (Auto: the game's language when there's a translation)
const char *i18n_lang(void);
// every translated text, one after another (the font's glyphs for it are made from these); NULL: English
const char *i18n_all_text(void);
// the menu's language setting changed: load its texts again (render thread, between frames; menu.mm rebuilds the fonts)
void i18n_reload(void);
// s in capitals, in place: ASCII and the accented letters of Latin-1 (é -> É); every other character stays as it is
void tr_upper(char *s);
#ifdef __cplusplus
}
#endif
