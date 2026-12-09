#include "chat/Markdown.h"
#include "common/Theme.h"

#include <QHash>
#include <QRegularExpression>
#include <QSet>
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

// —— Fenced-code syntax highlighting ——
// A deliberately small lexer: identifiers/keywords, numbers, strings and comments are colored;
// everything else is emitted escaped. Unknown languages fall back to plain escaped text.

struct CodeStyle {
    bool slashLine = false;  // //
    bool hashLine = false;   // #
    bool dashLine = false;   // --
    bool slashBlock = false; // /* ... */
    bool htmlComment = false;// <!-- ... -->
    bool luaBlock = false;   // --[[ ... ]]
    bool tripleQuoted = false;
    bool backtickString = false;
};

const QSet<QString> & codeKeywords(const QString & lang) {
    static const QSet<QString> empty;
    static const QSet<QString> common = {
        // C / C++
        "int", "void", "char", "short", "long", "float", "double", "bool", "unsigned", "signed",
        "const", "static", "extern", "inline", "constexpr", "volatile", "register", "typedef",
        "struct", "class", "enum", "union", "namespace", "using", "template", "typename",
        "public", "private", "protected", "virtual", "override", "final", "friend", "operator",
        "new", "delete", "this", "nullptr", "true", "false", "return", "if", "else", "for",
        "while", "do", "switch", "case", "default", "break", "continue", "goto", "sizeof",
        "auto", "static_cast", "dynamic_cast", "const_cast", "reinterpret_cast", "std",
        "include", "define", "undef", "ifdef", "ifndef", "endif", "pragma",
        // Java / Kotlin / C# / Swift / Scala / Dart
        "abstract", "extends", "implements", "interface", "package", "import", "throws", "throw",
        "try", "catch", "finally", "super", "instanceof", "synchronized", "volatile", "native",
        "fun", "val", "var", "when", "object", "data", "sealed", "companion", "init", "lateinit",
        "func", "guard", "let", "where", "protocol", "extension", "defer", "repeat", "inout",
        "readonly", "async", "await", "yield", "get", "set", "internal", "module",
        // JavaScript / TypeScript
        "function", "let", "var", "const", "typeof", "instanceof", "delete", "in", "of",
        "undefined", "null", "export", "default", "from", "as", "type", "keyof", "namespace",
        // Rust
        "fn", "mut", "impl", "trait", "match", "use", "mod", "pub", "crate", "self", "Self",
        "ref", "move", "unsafe", "dyn", "Some", "None", "Ok", "Err",
        // Go
        "func", "package", "type", "map", "chan", "go", "defer", "select", "range", "nil",
        "error", "byte", "rune", "uint", "uint64", "int64", "float64", "string",
        // PHP / Ruby / Lua
        "echo", "print", "require", "include", "foreach", "elseif", "endif", "endif",
        "function", "end", "then", "local", "nil", "and", "or", "not", "repeat", "until",
    };
    static const QSet<QString> python = {
        "def", "class", "return", "if", "elif", "else", "for", "while", "in", "not", "and",
        "or", "is", "None", "True", "False", "import", "from", "as", "with", "try", "except",
        "finally", "raise", "yield", "lambda", "pass", "break", "continue", "global",
        "nonlocal", "assert", "del", "async", "await", "self", "print", "range", "len",
        "str", "int", "float", "bool", "list", "dict", "set", "tuple",
    };
    static const QSet<QString> shell = {
        "if", "then", "else", "elif", "fi", "for", "while", "do", "done", "case", "esac",
        "function", "in", "local", "export", "return", "exit", "echo", "cd", "set", "unset",
        "source", "alias", "read", "shift", "test", "true", "false",
    };
    static const QSet<QString> sql = {
        "select", "from", "where", "insert", "into", "values", "update", "set", "delete",
        "create", "table", "alter", "drop", "join", "left", "right", "inner", "outer", "on",
        "group", "by", "order", "having", "limit", "offset", "as", "and", "or", "not",
        "null", "is", "in", "exists", "union", "all", "distinct", "case", "when", "then",
        "else", "end", "primary", "key", "foreign", "references", "index", "view",
    };
    static const QSet<QString> data = {"true", "false", "null", "yes", "no", "on", "off"};

    if (lang == "python" || lang == "py") return python;
    if (lang == "shell" || lang == "bash" || lang == "sh" || lang == "zsh") return shell;
    if (lang == "sql") return sql;
    if (lang == "json" || lang == "yaml" || lang == "yml") return data;
    if (lang == "c" || lang == "cpp" || lang == "c++" || lang == "objc" || lang == "objective-c"
        || lang == "csharp" || lang == "cs" || lang == "java" || lang == "kotlin"
        || lang == "swift" || lang == "scala" || lang == "dart" || lang == "javascript"
        || lang == "js" || lang == "typescript" || lang == "ts" || lang == "rust"
        || lang == "go" || lang == "php" || lang == "ruby" || lang == "lua") {
        return common;
    }
    return empty;
}

CodeStyle codeStyle(const QString & lang) {
    CodeStyle s;
    if (lang == "python" || lang == "py") {
        s.hashLine = true;
        s.tripleQuoted = true;
    } else if (lang == "shell" || lang == "bash" || lang == "sh" || lang == "zsh"
               || lang == "ruby" || lang == "yaml" || lang == "yml") {
        s.hashLine = true;
    } else if (lang == "sql") {
        s.dashLine = true;
        s.slashBlock = true;
    } else if (lang == "lua") {
        s.dashLine = true;
        s.luaBlock = true;
    } else if (lang == "html" || lang == "xml" || lang == "svg") {
        s.htmlComment = true;
    } else if (lang == "css" || lang == "scss" || lang == "less") {
        s.slashBlock = true;
    } else if (lang == "javascript" || lang == "js" || lang == "typescript" || lang == "ts") {
        s.slashLine = true;
        s.slashBlock = true;
        s.backtickString = true;
    } else if (lang == "go") {
        s.slashLine = true;
        s.slashBlock = true;
        s.backtickString = true;
    } else if (lang == "rust") {
        s.slashLine = true;
        s.slashBlock = true;
    } else if (lang == "php") {
        s.slashLine = true;
        s.slashBlock = true;
        s.hashLine = true;
    } else if (lang == "c" || lang == "cpp" || lang == "c++" || lang == "objc"
               || lang == "objective-c" || lang == "csharp" || lang == "cs" || lang == "java"
               || lang == "kotlin" || lang == "swift" || lang == "scala" || lang == "dart") {
        s.slashLine = true;
        s.slashBlock = true;
    }
    return s;
}

QString highlightCode(const QString & code, const QString & langRaw) {
    const QString lang = langRaw.trimmed().toLower();
    const QSet<QString> & keywords = codeKeywords(lang);
    const CodeStyle style = codeStyle(lang);
    const bool hasCommentRules = style.slashLine || style.hashLine || style.dashLine
                                 || style.slashBlock || style.htmlComment || style.luaBlock;
    // Unknown or plain-text blocks stay exactly as before: escaped, no coloring.
    if (keywords.isEmpty() && !hasCommentRules) {
        return code.toHtmlEscaped();
    }

    const ThemePalette & t = Theme::palette();
    const QString kwColor      = Theme::css(t.codeKeyword);
    const QString stringColor  = Theme::css(t.codeString);
    const QString commentColor = Theme::css(t.codeComment);
    const QString numberColor  = Theme::css(t.codeNumber);
    const QString funcColor    = Theme::css(t.codeFunction);

    QString out;
    out.reserve(code.size() + code.size() / 3);
    auto appendEscaped = [&out](const QString & text) { out += text.toHtmlEscaped(); };
    auto appendSpan = [&out](const QString & color, const QString & text) {
        out += QStringLiteral("<span style=\"color:%1;\">%2</span>")
                   .arg(color, text.toHtmlEscaped());
    };
    auto lineEnd = [&code](int from) {
        const int end = code.indexOf('\n', from);
        return end < 0 ? code.size() : end;
    };

    const int n = code.size();
    int i = 0;
    while (i < n) {
        const QChar c = code.at(i);

        if (style.htmlComment && code.mid(i, 4) == QStringLiteral("<!--")) {
            int end = code.indexOf(QStringLiteral("-->"), i + 4);
            end = end < 0 ? n : end + 3;
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }
        if (style.luaBlock && code.mid(i, 4) == QStringLiteral("--[[")) {
            int end = code.indexOf(QStringLiteral("]]"), i + 4);
            end = end < 0 ? n : end + 2;
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }
        if (style.slashBlock && c == '/' && i + 1 < n && code.at(i + 1) == '*') {
            int end = code.indexOf(QStringLiteral("*/"), i + 2);
            end = end < 0 ? n : end + 2;
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }
        if (style.hashLine && c == '#') {
            const int end = lineEnd(i);
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }
        if (style.dashLine && c == '-' && i + 1 < n && code.at(i + 1) == '-') {
            const int end = lineEnd(i);
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }
        if (style.slashLine && c == '/' && i + 1 < n && code.at(i + 1) == '/') {
            const int end = lineEnd(i);
            appendSpan(commentColor, code.mid(i, end - i));
            i = end;
            continue;
        }

        if (c == '"' || c == '\'') {
            const QString triple = QString(c).repeated(3);
            if (style.tripleQuoted && code.mid(i, 3) == triple) {
                int end = code.indexOf(triple, i + 3);
                end = end < 0 ? n : end + 3;
                appendSpan(stringColor, code.mid(i, end - i));
                i = end;
                continue;
            }
            int j = i + 1;
            while (j < n) {
                const QChar d = code.at(j);
                if (d == '\\' && j + 1 < n) {
                    j += 2;
                    continue;
                }
                if (d == c) {
                    j++;
                    break;
                }
                if (d == '\n') {
                    break;
                }
                j++;
            }
            appendSpan(stringColor, code.mid(i, j - i));
            i = j;
            continue;
        }
        if (style.backtickString && c == '`') {
            int end = code.indexOf('`', i + 1);
            end = end < 0 ? n : end + 1;
            appendSpan(stringColor, code.mid(i, end - i));
            i = end;
            continue;
        }

        if (c.isDigit()) {
            int j = i;
            if (c == '0' && i + 1 < n && (code.at(i + 1) == 'x' || code.at(i + 1) == 'X')) {
                j = i + 2;
                while (j < n) {
                    const QChar lower = code.at(j).toLower();
                    if (!code.at(j).isDigit() && !(lower >= QLatin1Char('a') && lower <= QLatin1Char('f'))) {
                        break;
                    }
                    j++;
                }
            } else {
                while (j < n) {
                    const QChar d = code.at(j);
                    const bool expSign = (d == '+' || d == '-') && j > i
                                         && (code.at(j - 1) == 'e' || code.at(j - 1) == 'E');
                    if (!d.isDigit() && d != '.' && d != '_' && d != 'e' && d != 'E' && !expSign) {
                        break;
                    }
                    j++;
                }
            }
            appendSpan(numberColor, code.mid(i, j - i));
            i = j;
            continue;
        }

        if (c.isLetter() || c == '_') {
            int j = i + 1;
            while (j < n && (code.at(j).isLetterOrNumber() || code.at(j) == '_')) {
                j++;
            }
            const QString word = code.mid(i, j - i);
            if (keywords.contains(word) || keywords.contains(word.toLower())) {
                appendSpan(kwColor, word);
            } else {
                int k = j;
                while (k < n && code.at(k).isSpace() && code.at(k) != '\n') {
                    k++;
                }
                if (k < n && code.at(k) == '(') {
                    appendSpan(funcColor, word);
                } else {
                    appendEscaped(word);
                }
            }
            i = j;
            continue;
        }

        appendEscaped(QString(c));
        i++;
    }
    return out;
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
                            preRadius, highlightCode(code, lang));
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
