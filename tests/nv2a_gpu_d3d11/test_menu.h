/* The settings menu for the back ends' tests, in place of settings_menu.c: a
 * picture the test makes. */
#ifndef TEST_MENU_H
#define TEST_MENU_H

#include "settings_menu.h"

#define TEST_MENU_W 24
#define TEST_MENU_H_ 16
#define TEST_MENU_X 10
#define TEST_MENU_Y 6

extern int g_test_menu_on;                      /* 0: no menu, as at the start */
extern int g_test_menu_client_w, g_test_menu_client_h;  /* of the last call */

/* The picture's left half: red at half strength, premultiplied; the right half:
 * the colour `right`, premultiplied by the caller. The number goes up. */
void test_menu_paint(uint32_t right);

/* The menu over `w` x `h` pixels that were all `under` before: how many are not
 * what they should be, by more than `tol` in a channel (alpha is not looked at). */
int test_menu_wrong(const uint32_t *px, int w, int h, uint32_t under, uint32_t right, int tol);
/* The same without a word about the first. */
int test_menu_wrong_quiet(const uint32_t *px, int w, int h, uint32_t under, uint32_t right, int tol);

#endif
