// Skróty nazw stref czasowych (CET, EST...) niezależne od języka systemu.
#pragma once
#include <string>

namespace ax {
std::string zoneAbbrev(const std::string& key, long long offsetSeconds);
}
