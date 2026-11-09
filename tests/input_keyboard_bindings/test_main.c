/*
 * input_keyboard_bindings test: see CMakeLists.txt.
 *
 * keyboard.c resolves the bindings in force: the built-in map unless a port
 * installs its own (xbox_InputKeyboardSetBindings), with the lines of the
 * file RECOMP_KEYBOARD_MAP names on top of either. This checks
 *
 *   - the map text: comments, a control's keys replaced, "none", diagonal,
 *     unknown controls and keys counted and the rest of the text still read;
 *   - a port's map resolved by the poll, and NULL going back to the map;
 *   - RECOMP_KEYBOARD_MAP read on top of the port's map at the next poll,
 *     and a missing file left alone;
 *   - RECOMP_KEY_SCRIPT: the timeline parsed and its keys held while live,
 *     and a scripted key reaching the poll with no window at all.
 *
 * The expected pads are written out from the control's meaning (a key bound
 * to right_trigger reads 255 in bAnalogButtons[7]), not from the resolver.
 */
#include "keyboard.h"
#include "input_map.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_checks;

#define CHECK(cond, ...) do { \
    g_checks++; \
    if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                   printf(__VA_ARGS__); printf("\n"); } } while (0)

static void set_env(const char *k, const char *v)
{
#ifdef _WIN32
    char buf[512];
    snprintf(buf, sizeof buf, "%s=%s", k, v ? v : "");
    _putenv(buf);
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}

/* The pad the poll makes with exactly these keys held. */
static void poll_with(const int *vks, int n, XBOX_INPUT_STATE *out)
{
    int i;
    xbox_InputKeysClear();
    for (i = 0; i < n; i++)
        xbox_InputKeySet(vks[i], 1);
    xbox_InputKeyboardState(out);
    xbox_InputKeysClear();
}

static int has_key(const InputBindings *b, int control, int vk)
{
    int i;
    for (i = 0; i < b->count[control]; i++)
        if (b->key[control][i] == vk)
            return 1;
    return 0;
}

/* ── map text ────────────────────────────────────────────────────────────── */

static void test_parse(void)
{
    InputBindings b;
    int rc;

    memset(&b, 0, sizeof b);
    rc = xbox_InputKeyboardMapParse(&b,
        "# a comment\r\n"
        "; another\n"
        "\n"
        "  a = Enter, Space  \n"
        "RIGHT_TRIGGER=w\n"
        "left_stick_left = A, Numpad4\n"
        "diagonal = round\n", "test");
    CHECK(rc == 0, "clean text rejected %d", rc);
    CHECK(b.count[INPUT_A] == 2 && has_key(&b, INPUT_A, XBOX_VK_RETURN)
          && has_key(&b, INPUT_A, XBOX_VK_SPACE), "a = Enter, Space");
    CHECK(b.count[INPUT_RIGHT_TRIGGER] == 1 && has_key(&b, INPUT_RIGHT_TRIGGER, 'W'),
          "right_trigger = W, case-insensitive");
    CHECK(b.count[INPUT_LSTICK_LEFT] == 2 && has_key(&b, INPUT_LSTICK_LEFT, 'A')
          && has_key(&b, INPUT_LSTICK_LEFT, XBOX_VK_NUMPAD4), "left_stick_left");
    CHECK(b.diagonal == INPUT_DIAGONAL_ROUND, "diagonal = round");

    /* A line replaces that control's keys; the others keep theirs. */
    rc = xbox_InputKeyboardMapParse(&b, "a = Z\ndiagonal = full\n", "test");
    CHECK(rc == 0, "second text rejected %d", rc);
    CHECK(b.count[INPUT_A] == 1 && has_key(&b, INPUT_A, 'Z'), "a replaced by Z");
    CHECK(b.count[INPUT_RIGHT_TRIGGER] == 1, "right_trigger kept");
    CHECK(b.diagonal == INPUT_DIAGONAL_FULL, "diagonal = full");

    /* "none" clears, and a bad line does not stop the rest. */
    rc = xbox_InputKeyboardMapParse(&b,
        "a = none\n"
        "no_such_control = Z\n"
        "b = X, no_such_key\n"
        "a line without equals\n"
        "diagonal = sideways\n"
        "y = V\n", "test");
    CHECK(rc == 4, "four rejections, got %d", rc);
    CHECK(b.count[INPUT_A] == 0, "a = none");
    CHECK(b.count[INPUT_B] == 1 && has_key(&b, INPUT_B, 'X'), "b keeps the key that was one");
    CHECK(b.count[INPUT_Y] == 1 && has_key(&b, INPUT_Y, 'V'), "the line after the bad ones is read");

    CHECK(xbox_InputKeyboardMapParse(NULL, "a = Z", "test") == -1, "NULL bindings");
    CHECK(xbox_InputKeyboardMapParse(&b, NULL, "test") == -1, "NULL text");
    CHECK(xbox_InputKeyboardMapLoad(&b, "no-such-file.ini") == -1, "missing file is -1");
}

/* ── a port's map, and back ──────────────────────────────────────────────── */

static void test_port_map(void)
{
    InputBindings b, got;
    XBOX_INPUT_STATE st;
    int w = 'W', enter = XBOX_VK_RETURN;

    set_env("RECOMP_KEYBOARD_MAP", NULL);

    /* The built-in map: W is the left stick up, Enter is START. */
    xbox_InputKeyboardSetBindings(NULL);
    poll_with(&w, 1, &st);
    CHECK(st.Gamepad.sThumbLY == 32767 && st.Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 0,
          "built-in: W is the left stick up");
    poll_with(&enter, 1, &st);
    CHECK(st.Gamepad.wButtons == XBOX_GAMEPAD_START, "built-in: Enter is START");

    /* A port's own: W is the right trigger, Enter is A. */
    xbox_InputKeyboardBindings(&b);
    CHECK(xbox_InputKeyboardMapParse(&b,
          "right_trigger = W\nleft_stick_up = none\na = Enter\nstart = Escape\n", "port") == 0,
          "port map parsed");
    xbox_InputKeyboardSetBindings(&b);
    xbox_InputKeyboardGetBindings(&got);
    CHECK(memcmp(&got, &b, sizeof b) == 0, "GetBindings is what was set");
    poll_with(&w, 1, &st);
    CHECK(st.Gamepad.sThumbLY == 0 && st.Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER] == 255,
          "port: W is the right trigger (LY %d, RT %d)",
          st.Gamepad.sThumbLY, st.Gamepad.bAnalogButtons[XBOX_BUTTON_RTRIGGER]);
    poll_with(&enter, 1, &st);
    CHECK(st.Gamepad.wButtons == 0 && st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255,
          "port: Enter is A, not START (buttons 0x%04X)", st.Gamepad.wButtons);
    {
        int x = 'X';
        poll_with(&x, 1, &st);
        CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_B] == 255,
              "port: a control the port did not name keeps the map's key");
    }

    /* NULL goes back to the map. */
    xbox_InputKeyboardSetBindings(NULL);
    poll_with(&w, 1, &st);
    CHECK(st.Gamepad.sThumbLY == 32767, "back to the built-in map");
}

/* ── RECOMP_KEYBOARD_MAP ─────────────────────────────────────────────────── */

static void test_file(void)
{
    static const char path[] = "input_keyboard_bindings_test.ini";
    InputBindings b;
    XBOX_INPUT_STATE st;
    FILE *f;
    int space = XBOX_VK_SPACE, enter = XBOX_VK_RETURN, z = 'Z';

    f = fopen(path, "wb");
    CHECK(f != NULL, "cannot write %s", path);
    if (!f)
        return;
    fputs("# the player's own\nstart = Space\n", f);
    fclose(f);

    /* On top of the built-in map: Space is START now, Enter is not, Z still A. */
    set_env("RECOMP_KEYBOARD_MAP", path);
    xbox_InputKeyboardSetBindings(NULL);
    poll_with(&space, 1, &st);
    CHECK(st.Gamepad.wButtons == XBOX_GAMEPAD_START, "file: Space is START");
    poll_with(&enter, 1, &st);
    CHECK(st.Gamepad.wButtons == 0, "file: Enter is no longer START");
    poll_with(&z, 1, &st);
    CHECK(st.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255, "file: Z is still A");
    xbox_InputKeyboardGetBindings(&b);
    CHECK(b.count[INPUT_START] == 1 && has_key(&b, INPUT_START, XBOX_VK_SPACE),
          "GetBindings includes the file");

    /* On top of a port's map too: the port put START on Escape, the file wins. */
    xbox_InputKeyboardBindings(&b);
    xbox_InputKeyboardMapParse(&b, "start = Escape\n", "port");
    xbox_InputKeyboardSetBindings(&b);
    poll_with(&space, 1, &st);
    CHECK(st.Gamepad.wButtons == XBOX_GAMEPAD_START, "file over the port's map");
    {
        int esc = XBOX_VK_ESCAPE;
        poll_with(&esc, 1, &st);
        CHECK(st.Gamepad.wButtons == 0, "the port's Escape was replaced");
    }

    /* A file that is not there changes nothing. */
    set_env("RECOMP_KEYBOARD_MAP", "no-such-file.ini");
    xbox_InputKeyboardSetBindings(&b);
    {
        int esc = XBOX_VK_ESCAPE;
        poll_with(&esc, 1, &st);
        CHECK(st.Gamepad.wButtons == XBOX_GAMEPAD_START, "missing file: the port's map stands");
    }

    set_env("RECOMP_KEYBOARD_MAP", NULL);
    xbox_InputKeyboardSetBindings(NULL);
    remove(path);
}

/* ── RECOMP_KEY_SCRIPT ───────────────────────────────────────────────────── */

static void test_script(void)
{
    uint8_t down[INPUT_KEY_COUNT];
    int n, bad = -1;

    n = xbox_InputKeyScriptParse("0:enter+z:1000, 500:a\n2000:no_such_key+w", &bad);
    CHECK(n == 3, "three steps, got %d", n);
    CHECK(bad == 1, "one unknown key, got %d", bad);

    memset(down, 0, sizeof down);
    xbox_InputKeyScriptApply(down, 10);
    CHECK(down[XBOX_VK_RETURN] && down['Z'] && !down['A'] && !down['W'],
          "t=10: Enter and Z held");
    memset(down, 0, sizeof down);
    xbox_InputKeyScriptApply(down, 600);
    CHECK(down[XBOX_VK_RETURN] && down['Z'] && down['A'], "t=600: step 2 joins");
    memset(down, 0, sizeof down);
    xbox_InputKeyScriptApply(down, 700);
    CHECK(!down['A'], "t=700: the default 150 ms hold is over");
    memset(down, 0, sizeof down);
    xbox_InputKeyScriptApply(down, 1000);
    CHECK(!down[XBOX_VK_RETURN] && !down['Z'], "t=1000: the 1000 ms hold is over");
    memset(down, 0, sizeof down);
    xbox_InputKeyScriptApply(down, 2050);
    CHECK(down['W'], "t=2050: the known key of a step with an unknown one");

    CHECK(xbox_InputKeyScriptParse("", &bad) == 0 && bad == 0, "empty script");
    CHECK(xbox_InputKeyScriptParse("enter", &bad) == 0 && bad == 1, "entry without <ms>");
    CHECK(xbox_InputKeyScriptParse(NULL, NULL) == 0, "NULL script");

    /* Through the poll, with no window: a step at 0 ms, held long enough for
     * the poll to land inside it, is START on the pad. The poll reads
     * RECOMP_KEY_SCRIPT itself only once, before any script is parsed, so
     * the steps are handed over here as that read does. */
    {
        XBOX_INPUT_STATE st;
        xbox_InputKeyScriptParse("0:enter:600000", &bad);
        xbox_InputKeysClear();
        xbox_InputKeyboardState(&st);
        CHECK(st.Gamepad.wButtons == XBOX_GAMEPAD_START,
              "scripted Enter reaches the poll (buttons 0x%04X)", st.Gamepad.wButtons);
        xbox_InputKeyScriptParse("", NULL);
        xbox_InputKeyboardState(&st);
        CHECK(st.Gamepad.wButtons == 0, "no script, no press");
    }
}

int main(void)
{
    test_parse();
    test_port_map();
    test_file();
    test_script();
    printf("%s: %d checks, %d failed\n",
           g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
