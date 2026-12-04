#pragma once

#include <cstdint>

// Coordinates are centered on the game's 1280x720 UI canvas.
bool Wwe13ClickControllerPrompt(double x, double y);
void Wwe13ClearControllerPromptClick();
void Wwe13ApplyControllerPromptInput(uint8_t* gamepad);
void Wwe13PublishControllerPrompts();

// Adds one normal player-one button pulse when the input path is idle.
bool Wwe13TryMenuMouseButton(uint16_t button);
