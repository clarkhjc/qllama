#pragma once

#include <QString>

// Find the multimodal projector (mmproj) that belongs to a GGUF model.
//
// Projector files are named inconsistently in the wild:
//   mmproj-model-f16.gguf, model.mmproj-Q8_0.gguf, model-mmproj.gguf, ...
// so any *.gguf in the model's directory whose file name contains "mmproj"
// (case-insensitive) is a candidate. When several candidates exist, the one
// whose base name shares the longest prefix with the model's base name wins.
//
// Returns an absolute path, or an empty string when no projector is found.
QString findMmprojForModel(const QString & modelPath);
