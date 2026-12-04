#pragma once

#include <QString>

// Convert Markdown to the HTML subset supported by QTextDocument
// (headings / bold / italic / inline code / fenced code blocks / lists / blockquotes / links / horizontal rules).
// Tolerates unclosed structures (e.g., streaming generation stopped midway).
namespace Markdown {
QString toHtml(const QString & md);
}
