#pragma once

#include <cstdint>

enum class MenuMouseAction { kHover, kConfirm, kBack, kStart, kUp, kDown };

bool Wwe13RecordMenuPointer(double x, double y, MenuMouseAction action);
void Wwe13CancelMenuTarget();
void Wwe13ClearMenuPointer();
int Wwe13DialogChoiceForText(const uint8_t* base, uint32_t text_id);
void Wwe13ObserveDialogChoice(const uint8_t* base, int choice, float left, float top,
                             float right, float bottom);
bool Wwe13RecordDialogPointer(double x, double y, MenuMouseAction action);
