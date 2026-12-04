#pragma once

#include <QString>

// Install file logging: all Qt log output (qInfo/qWarning/qCritical) is written to
// ~/Library/Logs/qllama/qllama.log (rotated to .1 past 5 MB) while still going to stderr.
void setupFileLogging();

// Current log file path (valid after setupFileLogging)
QString logFilePath();
