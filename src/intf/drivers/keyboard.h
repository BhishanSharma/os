// keyboard.h
#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdint.h>
#include <stddef.h>

// Special key codes returned by get_char(). Above 0xFF so they can never be
// mistaken for a typed character (the old values 0x48/0x50 were 'H' and 'P').
#define KEY_UP_ARROW    0x101
#define KEY_DOWN_ARROW  0x102
#define KEY_LEFT_ARROW  0x103
#define KEY_RIGHT_ARROW 0x104
#define KEY_HOME        0x105
#define KEY_END         0x106
#define KEY_PAGE_UP     0x107
#define KEY_PAGE_DOWN   0x108
#define KEY_DELETE      0x109
#define KEY_INSERT      0x10A
#define KEY_SUPER       0x10B    /* the Windows key, pressed and let go alone */
#define KEYMOD_SHIFT    0x1000   /* or-ed onto the navigation keys above */
#define KEYMOD_CTRL     0x2000
#define KEYMOD_SUPER    0x4000   /* or-ed onto a letter: the Windows key held with it */
#define KEYMOD_ALT      0x8000   /* or-ed onto Tab: Alt+Tab (with KEYMOD_SHIFT: backwards) */
#define KEY_ALT_UP      0x10C    /* Alt let go after Alt+Tab */
#define KEY_CTRL_Q  17
#define KEY_CTRL_S  19
#define KEY_CTRL_N  14
#define KEY_CTRL_D  4
#define KEY_CTRL_E  5
#define KEY_CTRL_C  3
#define KEY_SCROLL_UP    1001   /* Shift+Up: show older output */
#define KEY_SCROLL_DOWN  1002   /* Shift+Down */
#define KEY_SCREENSHOT   1003   /* Print Screen: the desktop saves a picture of the screen */

void keyboard_handler(void);
/* Feed one byte of PS/2 scan code set 1 (0xE0 prefix, 0x80 = release), as
 * the USB keyboard driver does. Call with interrupts off. */
void keyboard_scancode(uint8_t scancode);
void init_keyboard(void);
int get_char(void);
/* tap() -> a key (0: none yet) for this task, or -1: the keyboard as usual. */
void keyboard_set_tap(int (*tap)(void));
void get_line(char* buffer, size_t max_len);

// History functions
void history_add(const char* cmd);
const char* history_prev(void);
const char* history_next(void);

/* Waiting for a key: run the idle hook (e.g. redraw the status bar clock),
 * then halt until the next interrupt. */
void keyboard_set_idle_hook(void (*hook)(void));
void keyboard_idle(void);

/* Throw away the keys typed but not read yet. */
void keyboard_flush(void);

/* Queue a key as if it had been typed (mouse paste). 0 if the buffer is full. */
int keyboard_inject(int key);

/* Set by the keyboard interrupt on Ctrl+C (also queued as KEY_CTRL_C). */
extern volatile int keyboard_ctrl_c;

/* Keys pressed since boot (any key, as the scan codes arrive). */
extern volatile uint32_t keyboard_presses;

/* The layout of the keys (KEYBOARD_* in sys/syscall_nums.h). 0, or -1: no such layout. */
#define KEYBOARD_LAYOUTS 4
int keyboard_layout(void);
int keyboard_set_layout(int layout);

#endif
