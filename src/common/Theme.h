#pragma once

#include <QColor>
#include <QIcon>
#include <QString>
#include <QStringList>

// Theme palette.
// All widget styling lives in assets/themes/<name>.qss; this palette only covers what QSS
// cannot reach: chat HTML (bubbles/code blocks/tables), avatar gradients, status dot and
// monitor colors, and monochrome icon tinting.
struct ThemePalette {
    QString name; // light / dark / pink

    // Base
    QColor textPrimary;
    QColor textSecondary;
    QColor textMuted;
    QColor accent;
    QColor link;
    QColor icon;        // Monochrome SVG icon tint
    QColor placeholder; // Input placeholder text
    QColor windowBg;    // Window background (QPalette::Window)

    // Chat messages
    QColor userName;
    QColor assistantName;
    QColor userBubble;
    QColor userBubbleText;
    QColor assistantBubble;
    QColor assistantBubbleBorder;
    QColor avatarUser1;
    QColor avatarUser2;
    QColor avatarAssistant1;
    QColor avatarAssistant2;
    QColor welcomeTitle;
    QColor welcomeSubtitle;
    QColor statText;
    QColor errorText;

    // Markdown rendering
    QColor heading;         // Accent color for level 1/2 headings
    QColor codeBg;
    QColor codeHeaderBg;
    QColor codeText;
    QColor codeHeaderText;
    QColor codeBorder;
    // Code syntax highlighting
    QColor codeKeyword;
    QColor codeString;
    QColor codeComment;
    QColor codeNumber;
    QColor codeFunction;
    QColor inlineCodeBg;
    QColor inlineCodeText;
    QColor tableHeaderBg;
    QColor tableBorder;
    QColor tableAltBg;      // Table zebra striping
    QColor quoteBg;
    QColor quoteBorder;
    QColor quoteText;

    // Status dot and system monitor
    QColor dotIdle;
    QColor dotLoading;
    QColor dotOk;
    QColor dotError;
    QColor monitorOk;
    QColor monitorWarn;
    QColor monitorBad;
    QColor monitorNA;
};

namespace Theme {

// Current theme (effective after apply)
const ThemePalette & palette();
QString currentName();

// Supported themes: light / dark / pink
QStringList names();
QString     displayName(const QString & name); // Chinese display name (light / dark / pink)
bool        isValid(const QString & name);
QString     normalized(const QString & name);  // Fall back to light for invalid names

// Apply a theme: load assets/themes/<name>.qss and sync QPalette globally
void apply(const QString & name);

// Tint monochrome SVG icons with the theme color (-white variants stay unchanged for gradient buttons/avatars)
QIcon icon(const QString & svgPathOrName);

// QColor -> HTML/CSS color string (rgba() when the color has alpha)
QString css(const QColor & c);

} // namespace Theme
