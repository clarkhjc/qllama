#include "chat/Markdown.h"
#include "common/Theme.h"

#include <QRegularExpression>
#include <QStringList>

#include <functional>

namespace {

QString escape(const QString & s) {
    return s.toHtmlEscaped();
}

// Global regex replacement (QString::replace has no regex + callback overload, so hand-roll the match loop)
QString replaceAll(QString s, const QRegularExpression & re,
                   const std::function<QString(const QRegularExpressionMatch &)> & repl) {
    QString out;
    int last = 0;
    QRegularExpressionMatchIterator it = re.globalMatch(s);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        out += s.mid(last, m.capturedStart() - last);
        out += repl(m);
        last = m.capturedEnd();
    }
    out += s.mid(last);
    return out;
}

// Inline formatting: `code`, [text](url), **bold**, *italic*.
// The entry point first HTML-escapes the whole text, preventing tags such as <img>/<a> in model output from being
// treated as HTML and executed by QTextDocument; Markdown syntax characters are unaffected by escaping and can still be matched.
QString inlineFormat(QString s) {
    s = escape(s);

    // 1. Protect inline code with placeholders first so its content is not rewritten by later bold/italic rules
    static const QRegularExpression reCode("`([^`]*)`");
    QStringList codePieces;
    s = replaceAll(s, reCode, [&codePieces](const QRegularExpressionMatch & m) {
        codePieces << m.captured(1);
        return QStringLiteral("\x01%1\x02").arg(codePieces.size() - 1);
    });

    // 2. Links (theme color). Only allow http/https/mailto, avoiding local schemes such as file:;
    //    Text is already escaped at the entry point, so capture groups are used directly here.
    static const QRegularExpression reLink(R"(\[([^\]]+)\]\(([^)]+)\))");
    const QString linkColor = Theme::css(Theme::palette().link);
    s = replaceAll(s, reLink, [&linkColor](const QRegularExpressionMatch & m) {
        const QString url = m.captured(2);
        const QString lower = url.toLower();
        const bool safeScheme = lower.startsWith(QStringLiteral("http://"))
                                || lower.startsWith(QStringLiteral("https://"))
                                || lower.startsWith(QStringLiteral("mailto:"));
        if (!safeScheme) {
            return QStringLiteral("[%1](%2)").arg(m.captured(1), url); // Do not generate a clickable link
        }
        return QStringLiteral("<a href=\"%1\" style=\"color:%2;text-decoration:underline;\">%3</a>")
            .arg(url, linkColor, m.captured(1));
    });

    // 3. Bold
    static const QRegularExpression reBold(R"(\*\*([^*]+)\*\*)");
    s = replaceAll(s, reBold, [](const QRegularExpressionMatch & m) {
        return QStringLiteral("<b>%1</b>").arg(m.captured(1));
    });

    // 4. Italic
    static const QRegularExpression reItalic(R"(\*([^*]+)\*)");
    s = replaceAll(s, reItalic, [](const QRegularExpressionMatch & m) {
        return QStringLiteral("<i>%1</i>").arg(m.captured(1));
    });

    // 5. Restore inline code (theme color, pill style; content is already escaped, so do not escape again)
    const ThemePalette & t = Theme::palette();
    for (int i = 0; i < codePieces.size(); i++) {
        s.replace(QStringLiteral("\x01%1\x02").arg(i),
                  QStringLiteral("<code style=\"background:%1;color:%2;"
                                 "padding:2px 6px;border-radius:5px;font-size:13px;"
                                 "font-family:Menlo,monospace;\">%3</code>")
                      .arg(Theme::css(t.inlineCodeBg), Theme::css(t.inlineCodeText),
                           codePieces[i]));
    }
    return s;
}

// Format multi-line text line by line, then join with <br> (<br> must bypass the entry point's HTML escaping)
QString inlineFormatLines(const QStringList & lines) {
    QStringList formatted;
    formatted.reserve(lines.size());
    for (const QString & line : lines) {
        formatted << inlineFormat(line);
    }
    return formatted.join(QStringLiteral("<br>"));
}

// -- Table helpers --
// Separator lines such as |---|---| or | :--- | ---: |
static bool isTableSeparator(const QString & line) {
    const QString s = line.trimmed();
    if (!s.startsWith('|')) {
        return false;
    }
    QString inner = s.mid(1);
    if (inner.endsWith('|')) {
        inner.chop(1);
    }
    const QStringList cells = inner.split('|');
    if (cells.isEmpty()) {
        return false;
    }
    for (const QString & c : cells) {
        const QString t = c.trimmed();
        if (t.isEmpty()) {
            return false;
        }
        for (const QChar ch : t) {
            if (ch != '-' && ch != ':' && ch != ' ') {
                return false;
            }
        }
    }
    return true;
}

static QStringList tableCells(const QString & line) {
    QString s = line.trimmed();
    if (s.startsWith('|')) {
        s = s.mid(1);
    }
    if (s.endsWith('|')) {
        s.chop(1);
    }
    QStringList cells;
    const QStringList parts = s.split('|');
    for (const QString & p : parts) {
        cells << p.trimmed();
    }
    return cells;
}

} // namespace

QString Markdown::toHtml(const QString & md) {
    const ThemePalette & t = Theme::palette();
    const QStringList lines = md.split('\n');

    static const QRegularExpression reH   (R"(^(#{1,4})\s+(.*)$)");
    static const QRegularExpression reHr  (R"(^\s*(-{3,}|\*{3,})\s*$)");
    static const QRegularExpression reUl  (R"(^\s*[-*+]\s+(.*)$)");
    static const QRegularExpression reOl  (R"(^\s*\d+[.)]\s+(.*)$)");
    static const QRegularExpression reTask(R"(^\s*[-*+]\s+\[([ xX])\]\s+(.*)$)");

    QStringList out;
    int i = 0;
    while (i < lines.size()) {
        const QString line = lines[i];

        // Fenced code block (if unclosed, collect to the end of the text); dark background + language label bar
        if (line.trimmed().startsWith("```")) {
            const QString lang = line.trimmed().mid(3).trimmed();
            QString code;
            i++;
            while (i < lines.size() && !lines[i].trimmed().startsWith("```")) {
                if (!code.isEmpty()) {
                    code += '\n';
                }
                code += lines[i];
                i++;
            }
            i++; // Skip the closing ```
            const QString labelBar = lang.isEmpty() ? QString()
                : QStringLiteral(
                      "<div style=\"background-color:%1;color:%2;font-family:Menlo,monospace;"
                      "font-size:11px;padding:6px 14px;border-radius:12px 12px 0 0;\">"
                      "<span style=\"color:%3;\">●</span> %4</div>")
                      .arg(Theme::css(t.codeHeaderBg), Theme::css(t.codeHeaderText),
                           Theme::css(t.heading), escape(lang));
            const QString preRadius = lang.isEmpty()
                                          ? QStringLiteral("12px")
                                          : QStringLiteral("0 0 12px 12px");
            out << QStringLiteral(
                       "<div style=\"margin:12px 0;\">%1"
                       "<pre style=\"background-color:%2;color:%3;font-family:Menlo,monospace;"
                       "font-size:14px;font-weight:500;padding:12px 14px;margin:0;"
                       "border-radius:%4;\">%5</pre></div>")
                       .arg(labelBar, Theme::css(t.codeBg), Theme::css(t.codeText),
                            preRadius, escape(code));
            continue;
        }

        // Table: | header | + separator row + data rows (colored header + zebra striping)
        if (line.trimmed().startsWith('|') && i + 1 < lines.size() && isTableSeparator(lines[i + 1])) {
            const QStringList header = tableCells(line);
            i += 2; // Skip the header and separator rows
            QStringList rows;
            int rowIndex = 0;
            while (i < lines.size() && lines[i].trimmed().startsWith('|')) {
                const QString rowBg = (rowIndex % 2 == 1)
                                          ? QStringLiteral(" style=\"background-color:%1;\"")
                                                .arg(Theme::css(t.tableAltBg))
                                          : QString();
                QString row = QStringLiteral("<tr>");
                const QStringList cells = tableCells(lines[i]);
                for (const QString & c : cells) {
                    row += QStringLiteral("<td%1>%2</td>").arg(rowBg, inlineFormat(c));
                }
                row += QStringLiteral("</tr>");
                rows << row;
                rowIndex++;
                i++;
            }
            QString head = QStringLiteral("<tr>");
            for (const QString & c : header) {
                head += QStringLiteral(
                            "<th align=\"left\" style=\"background-color:%1;padding:8px 10px;"
                            "font-weight:600;\">%2</th>")
                            .arg(Theme::css(t.tableHeaderBg), inlineFormat(c));
            }
            head += QStringLiteral("</tr>");
            out << QStringLiteral(
                       "<table border=\"1\" cellspacing=\"0\" cellpadding=\"8\" width=\"100%\" "
                       "style=\"border-color:%1;border-radius:10px;margin:10px 0;\">%2%3</table>")
                       .arg(Theme::css(t.tableBorder), head, rows.join(""));
            continue;
        }

        // Headings: graded font sizes + accent color for the first two levels
        const auto mH = reH.match(line);
        if (mH.hasMatch()) {
            const int level = mH.captured(1).size();
            static const int sizes[] = {0, 24, 20, 17, 15};
            const int size = sizes[qBound(1, level, 4)];
            const QColor color = level <= 2 ? t.heading : t.textPrimary;
            out << QStringLiteral(
                       "<h%1 style=\"font-size:%2px;font-weight:700;color:%3;"
                       "margin:%4px 0 %5px 0;\">%6</h%1>")
                       .arg(level)
                       .arg(size)
                       .arg(Theme::css(color))
                       .arg(level == 1 ? 16 : 12)
                       .arg(level == 1 ? 10 : 6)
                       .arg(inlineFormat(mH.captured(2)));
            i++;
            continue;
        }

        // Horizontal rule: implemented as a thin-line table (QTextDocument has limited hr style support)
        if (reHr.match(line).hasMatch()) {
            out << QStringLiteral(
                       "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\" "
                       "style=\"margin:14px 0;\"><tr><td style=\"border-top:1px solid %1;\">"
                       "</td></tr></table>")
                       .arg(Theme::css(t.tableBorder));
            i++;
            continue;
        }

        // Blockquote: a table cell carries the background and left accent bar (QTextDocument has limited blockquote style support)
        if (line.trimmed().startsWith('>')) {
            QStringList quote;
            while (i < lines.size() && lines[i].trimmed().startsWith('>')) {
                quote << lines[i].trimmed().mid(1).trimmed();
                i++;
            }
            out << QStringLiteral(
                       "<table width=\"100%\" cellspacing=\"0\" cellpadding=\"0\" "
                       "style=\"margin:10px 0;\"><tr><td style=\"background-color:%1;"
                       "border-left:3px solid %2;padding:8px 14px;color:%3;\">%4</td></tr></table>")
                       .arg(Theme::css(t.quoteBg), Theme::css(t.quoteBorder),
                            Theme::css(t.quoteText), inlineFormatLines(quote));
            continue;
        }

        // Task list: - [ ] / - [x] (theme-colored check markers)
        if (reTask.match(line).hasMatch()) {
            QStringList items;
            while (i < lines.size()) {
                const auto m = reTask.match(lines[i]);
                if (!m.hasMatch()) {
                    break;
                }
                const bool done = m.captured(1) != " ";
                QString content = inlineFormat(m.captured(2));
                if (done) {
                    content = QStringLiteral("<s style=\"color:%1;\">%2</s>")
                                  .arg(Theme::css(t.textMuted), content);
                }
                const QString marker = done
                    ? QStringLiteral("<span style=\"color:%1;\">✔</span>").arg(Theme::css(t.heading))
                    : QStringLiteral("<span style=\"color:%1;\">☐</span>").arg(Theme::css(t.textMuted));
                items << QStringLiteral("<li style=\"list-style-type:none;margin:3px 0;\">%1&nbsp;&nbsp;%2</li>")
                             .arg(marker, content);
                i++;
            }
            out << QStringLiteral("<ul style=\"margin:6px 0;padding-left:8px;\">%1</ul>").arg(items.join(""));
            continue;
        }

        // Lists (adjacent items of the same kind merge into a single <ul>/<ol>)
        const bool isUl = reUl.match(line).hasMatch();
        const bool isOl = reOl.match(line).hasMatch();
        if (isUl || isOl) {
            QStringList items;
            while (i < lines.size()) {
                const auto m = isOl ? reOl.match(lines[i]) : reUl.match(lines[i]);
                if (!m.hasMatch()) {
                    break;
                }
                items << QStringLiteral("<li style=\"margin:3px 0;\">%1</li>")
                             .arg(inlineFormat(m.captured(1)));
                i++;
            }
            out << (isOl ? QStringLiteral("<ol style=\"margin:6px 0;padding-left:22px;\">")
                         : QStringLiteral("<ul style=\"margin:6px 0;padding-left:22px;\">"))
                   + items.join("")
                   + (isOl ? QStringLiteral("</ol>") : QStringLiteral("</ul>"));
            continue;
        }

        // Blank line
        if (line.trimmed().isEmpty()) {
            i++;
            continue;
        }

        // Normal paragraph: merge consecutive text lines
        QStringList para;
        while (i < lines.size()
               && !lines[i].trimmed().isEmpty()
               && !lines[i].trimmed().startsWith("```")
               && !lines[i].trimmed().startsWith('>')
               && !lines[i].trimmed().startsWith('|')
               && !reH.match(lines[i]).hasMatch()
               && !reHr.match(lines[i]).hasMatch()
               && !reUl.match(lines[i]).hasMatch()
               && !reOl.match(lines[i]).hasMatch()
               && !reTask.match(lines[i]).hasMatch()) {
            para << lines[i].trimmed();
            i++;
        }
        // Fallback: the current line matched no block-level rule (e.g., starts with | but is not a valid table);
        // the current line must be consumed, otherwise the main loop makes no progress and freezes the UI.
        if (para.isEmpty()) {
            para << line.trimmed();
            i++;
        }
        out << QStringLiteral("<p style=\"margin:6px 0;\">%1</p>").arg(inlineFormatLines(para));
    }
    return out.join("");
}
