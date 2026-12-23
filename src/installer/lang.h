// Every text in both languages, side by side: tr("français", "English").
#pragma once

#include <string>

namespace installer {

inline bool g_french = false;
inline const char* tr(const char* fr, const char* en) { return g_french ? fr : en; }

}  // namespace installer
