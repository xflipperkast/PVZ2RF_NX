/* MIT license; see LICENSE. */

#ifndef PVZ2_SOFTWARE_KEYBOARD_H
#define PVZ2_SOFTWARE_KEYBOARD_H

void software_keyboard_show(const char *initial, int maxlen);

void software_keyboard_show_prompt(const char *initial, int maxlen, const char *header,
                         const char *subtext, const char *guide);

void software_keyboard_show_numeric_prompt(const char *initial, int maxlen,
                                 const char *header, const char *subtext,
                                 const char *guide);

int software_keyboard_is_open(void);

const char *software_keyboard_text(void);

int software_keyboard_last_confirmed(void);

void software_keyboard_close(void);

#endif
