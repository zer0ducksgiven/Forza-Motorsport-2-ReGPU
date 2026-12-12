// Custom Race: a fourth Arcade option (hooks/custom_race.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// On in the settings (custom_race) and allowed: not with Rogue Mode or Forza Plus 2.
bool CustomRaceEnabled();

// True from the Custom Race menus' start to the Arcade menu.
bool CustomRaceOn();
// "FM2CUSTOM ..." from the menus' Lua (the luaD_throw hook in lua.cpp); true when it was one.
bool CustomRaceCommand(const char* text, size_t len);

// The menus, as kernel/zip_overlay.cpp rewrites the game's archives. `zip` and `member` as its BuiltIn has them.
bool CustomRacePatch(const std::string& zip, const std::string& member, std::vector<uint8_t>& data);
struct CustomRaceFile
{
    std::string member;
    std::vector<uint8_t> data;
};
// The file to add next to `member` (as it is after its own changes); its name is empty when there is none.
CustomRaceFile CustomRaceAdded(const std::string& zip, const std::string& member, const std::vector<uint8_t>& data);
