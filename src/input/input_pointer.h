// input_pointer.h — relative pointing devices (mice): their motion and
// buttons, summed for one reader.
//
// The sources are input_ext's (input_ext.h): a source's reports come here
// through input_ext_pointer, and input_ext's open, clear and close drop the
// source's pointer. A source is a mouse from its first report with motion or
// a button until it is dropped. The reader takes the motion summed over
// every source since its previous take, and reads the buttons of every
// mouse OR-ed together. One reader at a time: the UI's pointer device
// (input_ui.cpp) while the UI runs, the ELF host (elf_host.cpp) while a
// module runs. Every function may be called from any task.

#pragma once

#include <stdint.h>
#include <stdbool.h>

// input_ext's source count (INPUT_EXT_SOURCES).
#define INPUT_POINTER_SOURCES 12

#define INPUT_POINTER_LEFT   (1u << 0)
#define INPUT_POINTER_RIGHT  (1u << 1)
#define INPUT_POINTER_MIDDLE (1u << 2)

// The source is no mouse any more; its buttons no longer count. Called by
// input_ext only.
void input_pointer_drop(int src);

// One state report of a source: dx right and dy down in the device's own
// counts since its previous report, wheel notches (positive = away from
// the user), and the buttons held now (INPUT_POINTER_*). A report of no
// motion, no wheel and no button from a source that is not a mouse yet is
// dropped. Called by input_ext only (input_ext_pointer).
void input_pointer_feed(int src, int dx, int dy, int wheel, uint32_t buttons);

// Motion and wheel summed since the previous take, and the number of
// left-button presses (a button going down) in that time, so a click that
// went down and up between two takes is not lost. Zeroes the sums. Any
// pointer may be NULL: that value is dropped.
void input_pointer_take(int* dx, int* dy, int* wheel, int* left_presses);

// The buttons held now, every mouse's OR-ed.
uint32_t input_pointer_buttons(void);

// At least one source is a mouse.
bool input_pointer_any(void);
