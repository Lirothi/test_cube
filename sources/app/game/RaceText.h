#pragma once

#include <cstdio>
#include <string>

// Architecture plan R18.4: the race's lap time as text, for its own lines (app/game/Race.cpp) and for its results
// window (app/ui/RaceUi.cpp) -- moved out of Race.cpp's anonymous namespace when the drawing left app/game.
namespace game
{
    // 83.4 -> "1:23.4"; nothing run -> "-:--.-"
    inline std::string LapText(float seconds)
    {
        if (!(seconds > 0.0f)) { return "-:--.-"; }
        char text[24];
        const int minutes = static_cast<int>(seconds / 60.0f);
        std::snprintf(text, sizeof(text), "%d:%04.1f", minutes, seconds - 60.0f * static_cast<float>(minutes));
        return text;
    }
}
