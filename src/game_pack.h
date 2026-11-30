// ng2 - Ninja Gaiden II static recompilation
//
// Pictures from the game's own sprite packs, read from the player's game
// files (game_pack.cpp): the achievements panel's frame and plate.

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ng2::game_pack {

// A texture of a sprite pack in the game's archives (file: its id), as R G B
// A (its palette applied), if it's there at that size.
bool PackPicture(const std::filesystem::path& game_root, uint32_t file, const std::string& name, int width,
                 int height, std::vector<uint8_t>* rgba);

}  // namespace ng2::game_pack
