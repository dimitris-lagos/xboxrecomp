/* test_menu.h */
#include <stdio.h>
#include <stdlib.h>
#include "test_menu.h"

#define HALF_RED 0x80800000u

int g_test_menu_on;
int g_test_menu_client_w, g_test_menu_client_h;
static uint32_t s_px[TEST_MENU_W * TEST_MENU_H_];
static unsigned s_number;

void test_menu_paint(uint32_t right)
{
    int i;
    for (i = 0; i < TEST_MENU_W * TEST_MENU_H_; i++)
        s_px[i] = i % TEST_MENU_W < TEST_MENU_W / 2 ? HALF_RED : right;
    s_number++;
}

int settings_menu_picture(int client_w, int client_h, SettingsMenuPicture *out)
{
    g_test_menu_client_w = client_w;
    g_test_menu_client_h = client_h;
    if (!g_test_menu_on)
        return 0;
    out->pixels = s_px;
    out->width = TEST_MENU_W;
    out->height = TEST_MENU_H_;
    out->x = TEST_MENU_X;
    out->y = TEST_MENU_Y;
    out->number = s_number;
    return 1;
}

static int wrong_in(const uint32_t *px, int w, int h, uint32_t under, uint32_t right, int tol, int say)
{
    int x, y, c, wrong = 0;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            const int mx = x - TEST_MENU_X, my = y - TEST_MENU_Y;
            const uint32_t over = mx < 0 || my < 0 || mx >= TEST_MENU_W || my >= TEST_MENU_H_ ? 0
                                  : mx < TEST_MENU_W / 2 ? HALF_RED : right;
            for (c = 0; c < 24; c += 8) {
                const int want = (int)(over >> c & 0xFF)
                                 + ((int)(under >> c & 0xFF) * (255 - (int)(over >> 24)) + 127) / 255;
                if (abs((int)(px[y * w + x] >> c & 0xFF) - want) > tol) {
                    if (!wrong++ && say)
                        printf("menu: pixel %d,%d is %08X, channel %d should be %d\n", x, y,
                               px[y * w + x], c / 8, want);
                    break;
                }
            }
        }
    return wrong;
}

int test_menu_wrong(const uint32_t *px, int w, int h, uint32_t under, uint32_t right, int tol)
{
    return wrong_in(px, w, h, under, right, tol, 1);
}

int test_menu_wrong_quiet(const uint32_t *px, int w, int h, uint32_t under, uint32_t right, int tol)
{
    return wrong_in(px, w, h, under, right, tol, 0);
}
