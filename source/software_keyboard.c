/* MIT license; see LICENSE. */

#include <switch.h>
#include <string.h>
#include <stdio.h>

#include "software_keyboard.h"
#include "runtime_support.h"

static Mutex g_lock;
static int   g_inited = 0;
static int   g_open = 0;
static char  g_text[1024] = "";
static int   g_confirmed = 0;

static void ensure_init(void) {
  if (!g_inited) { mutexInit(&g_lock); g_inited = 1; }
}

static void software_keyboard_show_impl(const char *initial, int maxlen, const char *header,
                              const char *subtext, const char *guide,
                              int numeric) {
  ensure_init();

  mutexLock(&g_lock);
  if (g_open) { mutexUnlock(&g_lock); return; }
  g_open = 1;
  mutexUnlock(&g_lock);

  if (maxlen <= 0 || maxlen > 1000) maxlen = 32;

  char out[1024] = "";
  int confirmed = 0;
  SwkbdConfig kbd;
  Result rc = swkbdCreate(&kbd, 0);
  if (R_SUCCEEDED(rc)) {
    swkbdConfigMakePresetDefault(&kbd);
    if (numeric) swkbdConfigSetType(&kbd, SwkbdType_NumPad);
    if (initial && initial[0]) swkbdConfigSetInitialText(&kbd, initial);
    if (header && header[0]) swkbdConfigSetHeaderText(&kbd, header);
    if (subtext && subtext[0]) swkbdConfigSetSubText(&kbd, subtext);
    if (guide && guide[0]) swkbdConfigSetGuideText(&kbd, guide);
    swkbdConfigSetStringLenMax(&kbd, (u32)maxlen);
    swkbdConfigSetBlurBackground(&kbd, true);
    rc = swkbdShow(&kbd, out, sizeof(out));
    swkbdClose(&kbd);
    confirmed = R_SUCCEEDED(rc);
    if (!confirmed)
      snprintf(out, sizeof(out), "%s", initial ? initial : "");
  } else {
    (void)0;
    snprintf(out, sizeof(out), "%s", initial ? initial : "");
    confirmed = 0;
  }

  if ((int)strlen(out) > maxlen * 4) out[maxlen * 4] = '\0';

  mutexLock(&g_lock);
  snprintf(g_text, sizeof(g_text), "%s", out);
  g_confirmed = confirmed;
  g_open = 0;
  mutexUnlock(&g_lock);
}

void software_keyboard_show_prompt(const char *initial, int maxlen, const char *header,
                         const char *subtext, const char *guide) {
  software_keyboard_show_impl(initial, maxlen, header, subtext, guide, 0);
}

void software_keyboard_show_numeric_prompt(const char *initial, int maxlen,
                                 const char *header, const char *subtext,
                                 const char *guide) {
  software_keyboard_show_impl(initial, maxlen, header, subtext, guide, 1);
}

void software_keyboard_show(const char *initial, int maxlen) {
  software_keyboard_show_prompt(initial, maxlen, NULL, NULL, NULL);
}

int software_keyboard_is_open(void) {
  if (!g_inited) return 0;
  mutexLock(&g_lock);
  const int o = g_open;
  mutexUnlock(&g_lock);
  return o;
}

const char *software_keyboard_text(void) {
  return g_text;
}

int software_keyboard_last_confirmed(void) {
  if (!g_inited) return 0;
  mutexLock(&g_lock);
  const int confirmed = g_confirmed;
  mutexUnlock(&g_lock);
  return confirmed;
}

void software_keyboard_close(void) {
  ensure_init();
  mutexLock(&g_lock);
  g_open = 0;
  mutexUnlock(&g_lock);
}
