// input_pointer.h — relative pointing devices (mice): their motion and
// buttons, summed for one reader.
//
// A source (one mouse) opens a slot, sends state reports through
// input_pointer_feed, and closes the slot when it goes. The reader takes the
// motion summed over every source since its previous take, and reads the
// buttons of every open source OR-ed together. One reader at a time: the UI's
// pointer device (input_ui.cpp) while the UI runs, the ELF host
// (elf_host.cpp) while a module runs. Every function may be called from any
// task.

#pragma once

#include <stdint.h>
#include <stdbool.h>

#define INPUT_POINTER_SOURCES 12

#define INPUT_POINTER_LEFT   (1u << 0)
#define INPUT_POINTER_RIGHT  (1u << 1)
#define INPUT_POINTER_MIDDLE (1u << 2)

// A free source slot, -1 when all INPUT_POINTER_SOURCES are open.
int input_pointer_open(void);

// The slot is free again; its buttons no longer count.
void input_pointer_close(int src);

// One state report of an open source: dx right and dy down in the device's
// own counts since its previous report, wheel notches (positive = away from
// the user), and the buttons held now (INPUT_POINTER_*). A report for a slot
// that is not open is dropped.
void input_pointer_feed(int src, int dx, int dy, int wheel, uint32_t buttons);

// Motion and wheel summed since the previous take, and the number of
// left-button presses (a button going down) in that time, so a click that
// went down and up between two takes is not lost. Zeroes the sums. Any
// pointer may be NULL: that value is dropped.
void input_pointer_take(int* dx, int* dy, int* wheel, int* left_presses);

// The buttons held now, every open source's OR-ed.
uint32_t input_pointer_buttons(void);

// At least one source is open.
bool input_pointer_any(void);
