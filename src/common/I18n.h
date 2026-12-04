#pragma once

#include <QString>

class QWidget;

// Lightweight i18n: Chinese is the source language and English is served by a built-in dictionary.
// - Dynamic text in code is produced with I18n::t("<Chinese source text>")
// - Static text in .ui files is replaced in place by I18n::retranslateTree(widget) on switch
//   (Chinese->English uses the dictionary, English->Chinese uses the reverse dictionary, so no
//   setupUi call is needed)
namespace I18n {

QString current();          // "zh" / "en"
QString normalized(const QString & code);
bool    isEnglish();
void    setLanguage(const QString & code);

QString t(const QString & zh);
QString t(const char * zh);

// Walk the widget tree and translate window titles, labels/buttons/group boxes/tab text,
// placeholder text, tooltips, spin box special values and combo box items
void retranslateTree(QWidget * root);

} // namespace I18n
