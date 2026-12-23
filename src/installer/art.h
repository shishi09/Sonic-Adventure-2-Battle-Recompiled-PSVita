// The PS Vita bubble's pictures, from the player's own disc (what tools/vita/mklivearea.py does for the
// command-line build): icon0.png, bg.png, startup.png, as the 8-bit palette PNGs the Vita wants.
#pragma once

#include "launcher/disc.h"

#include <filesystem>
#include <string>

namespace installer {

bool makeBubbleArt(launcher::Disc& disc, const std::filesystem::path& dir, std::string& error);

// A zlib stream (fixed Huffman codes, 32 KB window): enough for the pictures above.
std::vector<uint8_t> zlibCompress(const std::vector<uint8_t>& data);

}  // namespace installer
