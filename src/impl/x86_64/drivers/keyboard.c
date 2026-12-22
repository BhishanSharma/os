#include "drivers/keyboard.h"
#include "lib/print.h"
#include "../lib/ports.h"
#include "lib/string.h"
#include "drivers/pic.h"
#include "sys/task.h"
#include "drivers/mouse.h"

#define KEYBOARD_DATA_PORT 0x60
#define HISTORY_SIZE 20
#define MAX_CMD_LEN 256

#define SHIFT_UP_COMBO   KEY_SCROLL_UP
#define SHIFT_DOWN_COMBO KEY_SCROLL_DOWN

static int ctrl_pressed = 0;
static int shift_pressed = 0;
static int caps_lock = 0;

static int key_buffer[256];
static int buffer_index = 0;
static int extended_scancode = 0;
static int super_pressed, super_used;   /* the Windows key: alone, the launcher; with a letter, a desktop shortcut */
volatile int keyboard_ctrl_c = 0;   // set on every Ctrl+C; whoever cares clears it

// Command history
static char command_history[HISTORY_SIZE][MAX_CMD_LEN];
static int history_count = 0;
static int history_index = -1;
static int history_current = 0;

// Normal characters (unshifted), US layout
static const unsigned char us_normal[128] = {
    0,  27, '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t', 'q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`',  0,'\\','z',
    'x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ',
};

// Shifted characters
static const unsigned char us_shift[128] = {
    0,  27, '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t', 'Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~',  0,'|','Z',
    'X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ',
};

/* The other layouts (SYSTEM_REGION, System Settings): the keys that differ
 * from US. Characters are Latin-1 (0xE9 = e acute), 0x80 is the euro sign;
 * keys that would be dead keys give their character at once. */
typedef struct { unsigned char code, normal, shift, altgr; } keydiff_t;

static const keydiff_t uk_keys[] = {
    { 0x03, '2', '"', 0 }, { 0x04, '3', 0xA3, 0 }, { 0x05, '4', '$', 0x80 }, { 0x28, '\'', '@', 0 },
    { 0x29, '`', 0xAC, 0xA6 }, { 0x2B, '#', '~', 0 }, { 0x56, '\\', '|', 0 }, { 0 },
};
static const keydiff_t de_keys[] = {
    { 0x03, '2', '"', 0xB2 }, { 0x04, '3', 0xA7, 0xB3 }, { 0x07, '6', '&', 0 }, { 0x08, '7', '/', '{' },
    { 0x09, '8', '(', '[' }, { 0x0A, '9', ')', ']' }, { 0x0B, '0', '=', '}' }, { 0x0C, 0xDF, '?', '\\' },
    { 0x0D, 0xB4, '`', 0 }, { 0x10, 'q', 'Q', '@' }, { 0x12, 'e', 'E', 0x80 }, { 0x15, 'z', 'Z', 0 },
    { 0x2C, 'y', 'Y', 0 }, { 0x1A, 0xFC, 0xDC, 0 }, { 0x1B, '+', '*', '~' }, { 0x27, 0xF6, 0xD6, 0 },
    { 0x28, 0xE4, 0xC4, 0 }, { 0x29, '^', 0xB0, 0 }, { 0x2B, '#', '\'', 0 }, { 0x32, 'm', 'M', 0xB5 },
    { 0x33, ',', ';', 0 }, { 0x34, '.', ':', 0 }, { 0x35, '-', '_', 0 }, { 0x56, '<', '>', '|' }, { 0 },
};
static const keydiff_t fr_keys[] = {
    { 0x02, '&', '1', 0 }, { 0x03, 0xE9, '2', '~' }, { 0x04, '"', '3', '#' }, { 0x05, '\'', '4', '{' },
    { 0x06, '(', '5', '[' }, { 0x07, '-', '6', '|' }, { 0x08, 0xE8, '7', '`' }, { 0x09, '_', '8', '\\' },
    { 0x0A, 0xE7, '9', '^' }, { 0x0B, 0xE0, '0', '@' }, { 0x0C, ')', 0xB0, ']' }, { 0x0D, '=', '+', '}' },
    { 0x10, 'a', 'A', 0 }, { 0x11, 'z', 'Z', 0 }, { 0x12, 'e', 'E', 0x80 }, { 0x1A, '^', 0xA8, 0 },
    { 0x1B, '$', 0xA3, 0xA4 }, { 0x1E, 'q', 'Q', 0 }, { 0x27, 'm', 'M', 0 }, { 0x28, 0xF9, '%', 0 },
    { 0x29, 0xB2, 0, 0 }, { 0x2B, '*', 0xB5, 0 }, { 0x2C, 'w', 'W', 0 }, { 0x32, ',', '?', 0 },
    { 0x33, ';', '.', 0 }, { 0x34, ':', '/', 0 }, { 0x35, '!', 0xA7, 0 }, { 0x56, '<', '>', 0 }, { 0 },
};
static const keydiff_t *const layouts[KEYBOARD_LAYOUTS] = { 0, uk_keys, de_keys, fr_keys };
static int layout_now;

/* What a key gives in the layout in force: how = 0, 1 (Shift), 2 (AltGr). */
static unsigned char key_char(uint8_t code, int how) {
    for (const keydiff_t *k = layouts[layout_now]; k && k->code; k++)
        if (k->code == code) return how == 2 ? k->altgr : how ? k->shift : k->normal;
    return how == 2 ? 0 : how ? us_shift[code] : us_normal[code];
}

int keyboard_layout(void) { return layout_now; }
int keyboard_set_layout(int layout) {
    if (layout < 0 || layout >= KEYBOARD_LAYOUTS) return -1;
    layout_now = layout;
    return 0;
}

static int alt_pressed, altgr_pressed, alt_tabbed;

void keyboard_handler() {
    // The controller also carries the mouse: a byte from it is not a key.
    if (inb(0x64) & 0x20) {
        mouse_handle_byte(inb(KEYBOARD_DATA_PORT));
        return;
    }
    keyboard_scancode(inb(KEYBOARD_DATA_PORT));
}

/* One byte of PS/2 scan code set 1, from the keyboard port or translated
 * from a USB keyboard. */
volatile uint32_t keyboard_presses;

void keyboard_scancode(uint8_t scancode) {
    if (!(scancode & 0x80) && scancode != 0xE0) keyboard_presses++;   /* (a key went down: sleep ends) */
    // Check for extended scancode prefix (0xE0)
    if (scancode == 0xE0) {
        extended_scancode = 1;
        return;
    }

    // Handle key releases
    if (scancode & 0x80) {
        int was_extended = extended_scancode;
        scancode &= 0x7F;  // Remove release bit
        extended_scancode = 0;  // E0-prefixed releases (arrows) end here too
        if (was_extended && (scancode == 0x5B || scancode == 0x5C)) {   /* the Windows key comes up */
            if (super_pressed && !super_used && buffer_index < (int)(sizeof(key_buffer) / sizeof(key_buffer[0])) - 2) {
                key_buffer[buffer_index++] = KEY_SUPER;
                key_buffer[buffer_index] = 0;
            }
            super_pressed = 0;
            return;
        }

        if (scancode == 0x38) {                                 /* Alt: Alt+Tab has chosen its window */
            if (was_extended) altgr_pressed = 0;
            else alt_pressed = 0;
            if (!was_extended && alt_tabbed && buffer_index < (int)(sizeof(key_buffer) / sizeof(key_buffer[0])) - 2) {
                key_buffer[buffer_index++] = KEY_ALT_UP;
                key_buffer[buffer_index] = 0;
            }
            if (!was_extended) alt_tabbed = 0;
            return;
        }
        // Track modifier key releases
        if (scancode == 0x1D) ctrl_pressed = 0;   // Left or right Ctrl
        if (scancode == 0x2A || scancode == 0x36) shift_pressed = 0;  // Shift
        return;
    }

    // Buffer full (nobody is reading keys): drop the key rather than overflow.
    if (buffer_index >= (int)(sizeof(key_buffer) / sizeof(key_buffer[0])) - 2) {
        extended_scancode = 0;
        return;
    }

    // Handle key presses
    if (extended_scancode) {
        if (scancode == 0x5B || scancode == 0x5C) {         /* the Windows key goes down */
            if (!super_pressed) super_used = 0;
            super_pressed = 1;
            extended_scancode = 0;
            return;
        }
        if (super_pressed) {
            super_used = 1;
            if (print_graphics_mode() >= 2 && (scancode == 0x48 || scancode == 0x50 || scancode == 0x4B || scancode == 0x4D)) {
                key_buffer[buffer_index++] = KEYMOD_SUPER |     /* Windows key + an arrow: the desktop's */
                    (scancode == 0x48 ? KEY_UP_ARROW : scancode == 0x50 ? KEY_DOWN_ARROW :
                     scancode == 0x4B ? KEY_LEFT_ARROW : KEY_RIGHT_ARROW);
                key_buffer[buffer_index] = 0;
                extended_scancode = 0;
                return;
            }
        }
        // Arrow keys
        switch (scancode) {
            case 0x1D: ctrl_pressed = 1; break;   // Right Ctrl (E0 1D)
            case 0x38: altgr_pressed = 1; break;  // AltGr (E0 38)
            case 0x48:
                if (shift_pressed)
                    key_buffer[buffer_index++] = SHIFT_UP_COMBO;
                else
                    key_buffer[buffer_index++] = KEY_UP_ARROW | (ctrl_pressed ? KEYMOD_CTRL : 0);
                break;
            case 0x50:
                if (shift_pressed)
                    key_buffer[buffer_index++] = SHIFT_DOWN_COMBO;
                else
                    key_buffer[buffer_index++] = KEY_DOWN_ARROW | (ctrl_pressed ? KEYMOD_CTRL : 0);
                break;
            case 0x37: key_buffer[buffer_index++] = KEY_SCREENSHOT; break;   // Print Screen (E0 2A E0 37)
            default: {
                /* The other navigation keys, with Shift and Ctrl as flags
                 * (Shift+Left selects, Ctrl+Right jumps a word, ...). */
                int nav = scancode == 0x4B ? KEY_LEFT_ARROW : scancode == 0x4D ? KEY_RIGHT_ARROW :
                          scancode == 0x47 ? KEY_HOME : scancode == 0x4F ? KEY_END :
                          scancode == 0x49 ? KEY_PAGE_UP : scancode == 0x51 ? KEY_PAGE_DOWN :
                          scancode == 0x53 ? KEY_DELETE : scancode == 0x52 ? KEY_INSERT : 0;
                if (nav)
                    key_buffer[buffer_index++] = nav | (shift_pressed ? KEYMOD_SHIFT : 0) | (ctrl_pressed ? KEYMOD_CTRL : 0);
                break;
            }
        }
        extended_scancode = 0;
    } else {
        // Track modifier keys
        if (scancode == 0x1D) {  // Left Ctrl
            ctrl_pressed = 1;
            return;
        }
        if (scancode == 0x2A || scancode == 0x36) {  // Shift
            shift_pressed = 1;
            return;
        }
        if (scancode == 0x38) {  // Alt
            alt_pressed = 1;
            return;
        }
        if (alt_pressed && scancode == 0x0F && print_graphics_mode() >= 2) {   // Alt+Tab: the desktop's
            alt_tabbed = 1;
            key_buffer[buffer_index++] = KEYMOD_ALT | '\t' | (shift_pressed ? KEYMOD_SHIFT : 0);
            key_buffer[buffer_index] = 0;
            return;
        }
        if (scancode == 0x3A) {  // Caps Lock
            caps_lock = !caps_lock;
            return;
        }
        
        if (super_pressed) {                                /* Windows key + a letter: the desktop's */
            unsigned char c = key_char(scancode, 0);
            super_used = 1;
            if (c >= 'a' && c <= 'z') key_buffer[buffer_index++] = KEYMOD_SUPER | c;
            key_buffer[buffer_index] = '\0';
            return;
        }
        // Handle Ctrl combinations
        if (ctrl_pressed) {
            unsigned char c = key_char(scancode, 0);
            if (c < 'a' || c > 'z') return;
            switch (c) {
                case 'c':
                    if (mouse_selection_active()) {                          // copy the selection
                        mouse_request_copy();
                        return;
                    }
                    key_buffer[buffer_index++] = KEY_CTRL_C;
                    keyboard_ctrl_c = 1;
                    break;
                case 'v':                                                    // paste
                    if (print_graphics_mode() >= 2) {                        // the desktop: the app's
                        key_buffer[buffer_index++] = 22;
                        break;
                    }
                    mouse_request_paste();                                   // the console's clipboard
                    return;
                default:                                                     // any other letter: its control
                    key_buffer[buffer_index++] = c - 'a' + 1;                // code (Ctrl+A = 1, Ctrl+Z = 26)
                    break;
            }
        } else {
            // Normal key - apply shift or caps lock
            unsigned char c = key_char(scancode, altgr_pressed ? 2 : shift_pressed ? 1 : 0);
            if (altgr_pressed && !c) c = key_char(scancode, shift_pressed);
            // Apply caps lock to letters only
            if (caps_lock && !shift_pressed && ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)))
                c = (unsigned char)(c - 32);  // Convert to uppercase
            if (c >= 0x80 && print_graphics_mode() < 2) c = 0;   // the text console is ASCII
            if (c) key_buffer[buffer_index++] = c;
        }
    }
    key_buffer[buffer_index] = '\0';
}

void enable_irq(uint8_t irq) {
    if (irq < 8)
        outb(0x21, inb(0x21) & ~(1 << irq));
    else {
        outb(0xA1, inb(0xA1) & ~(1 << (irq - 8)));
        outb(0x21, inb(0x21) & ~(1 << 2));   // cascade line: slave -> master
    }
}

void init_keyboard() {
    print_str("Keyboard initialized\n");
    enable_irq(1);
}

static void (*idle_hook)(void);

void keyboard_set_idle_hook(void (*hook)(void)) {
    idle_hook = hook;
}

void keyboard_idle(void) {
    if (idle_hook) idle_hook();
    if (task_running())
        task_sleep(10);              // one tick: other tasks run, or the CPU halts
    else
        __asm__ volatile("hlt");
}

void keyboard_flush(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    buffer_index = 0;
    keyboard_ctrl_c = 0;
    if (flags & 0x200) __asm__ volatile("sti");
}

int keyboard_inject(int key) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    int ok = buffer_index < (int)(sizeof(key_buffer) / sizeof(key_buffer[0])) - 2;
    if (ok) key_buffer[buffer_index++] = key;
    if (flags & 0x200) __asm__ volatile("sti");
    return ok;
}

static int (*key_tap)(void);
void keyboard_set_tap(int (*tap)(void)) { key_tap = tap; }

int get_char() {
    if (key_tap) {                        /* a kernel command in a Terminal window: its pipe */
        int t = key_tap();
        if (t >= 0) return t;
    }
    // The keyboard interrupt appends to the same buffer: keep it out meanwhile.
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    int c = 0;
    if (buffer_index > 0) {
        c = key_buffer[0];
        for (int i = 0; i < buffer_index - 1; i++)
            key_buffer[i] = key_buffer[i+1];
        buffer_index--;
    }
    if (flags & 0x200) __asm__ volatile("sti");
    return c;
}

// Add command to history
void history_add(const char* cmd) {
    if (cmd[0] == '\0') return;  // Don't add empty commands
    
    // Check if it's the same as the last command
    if (history_count > 0 && 
        strcmp(command_history[(history_current - 1 + HISTORY_SIZE) % HISTORY_SIZE], cmd) == 0) {
        return;  // Don't add duplicates
    }
    
    // Copy command to history
    int i = 0;
    while (cmd[i] && i < MAX_CMD_LEN - 1) {
        command_history[history_current][i] = cmd[i];
        i++;
    }
    command_history[history_current][i] = '\0';
    
    // Update history pointers
    history_current = (history_current + 1) % HISTORY_SIZE;
    if (history_count < HISTORY_SIZE) {
        history_count++;
    }
    history_index = -1;  // Reset browsing position
}

// Get previous command from history
const char* history_prev() {
    if (history_count == 0) return NULL;
    
    if (history_index == -1) {
        history_index = (history_current - 1 + HISTORY_SIZE) % HISTORY_SIZE;
    } else {
        int prev = (history_index - 1 + HISTORY_SIZE) % HISTORY_SIZE;
        if (prev == history_current) return NULL;  // Reached oldest
        history_index = prev;
    }
    
    return command_history[history_index];
}

// Get next command from history
const char* history_next() {
    if (history_index == -1) return NULL;
    
    int next = (history_index + 1) % HISTORY_SIZE;
    if (next == history_current) {
        history_index = -1;
        return "";  // Return empty to clear line
    }
    
    history_index = next;
    return command_history[history_index];
}

void get_line(char* buffer, size_t max_len) {
    size_t index = 0;
    buffer[0] = '\0';

    while (1) {
        int c = get_char();
        if (!c) {
            keyboard_idle();
            continue;
        }

        // Handle arrow keys FIRST - before any other processing
        if (c == KEY_UP_ARROW) {
            const char* prev_cmd = history_prev();
            if (prev_cmd) {
                // Clear current line
                while (index > 0) {
                    print_str("\b \b");
                    index--;
                }
                
                // Display previous command
                index = 0;
                while (prev_cmd[index] && index < max_len - 1) {
                    buffer[index] = prev_cmd[index];
                    print_char(prev_cmd[index]);
                    index++;
                }
                buffer[index] = '\0';
            }
            continue;  // CRITICAL: Skip rest of loop
        }
        
        if (c == KEY_DOWN_ARROW) {
            const char* next_cmd = history_next();
            if (next_cmd != NULL) {
                // Clear current line
                while (index > 0) {
                    print_str("\b \b");
                    index--;
                }
                
                // Display next command
                index = 0;
                while (next_cmd[index] && index < max_len - 1) {
                    buffer[index] = next_cmd[index];
                    print_char(next_cmd[index]);
                    index++;
                }
                buffer[index] = '\0';
            }
            continue;  // Skip rest of loop
        }

        if (c == SHIFT_UP_COMBO) {
            scroll_up_lines(1);
            continue;
        }

        if (c == SHIFT_DOWN_COMBO) {
            scroll_down_lines(1);
            continue;
        }
        
        // Filter out ALL other special keys (left/right arrows, Ctrl combinations)
        if (c >= 0x80 || (c < 32 && c != '\b' && c != '\n' && c != '\r')) {
            continue;  // Silently ignore
        }

        // Handle backspace
        if (c == '\b') {
            if (index > 0) {
                index--;
                print_str("\b \b");
            }
            continue;
        }

        // Handle enter
        if (c == '\n' || c == '\r') {
            buffer[index] = '\0';
            print_str("\n");
            
            // Add to history if not empty
            if (index > 0) {
                history_add(buffer);
            }
            break;
        }

        // Normal character
        if (index < max_len - 1) {
            buffer[index++] = c;
            print_char(c);
        }
    }
}