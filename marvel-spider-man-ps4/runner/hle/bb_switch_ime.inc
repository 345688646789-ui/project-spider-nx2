// SPDX-License-Identifier: GPL-2.0-or-later
// PS4 on-screen keyboard dialog (libSceImeDialog: sceImeDialogInit/GetStatus/GetResult/Term/Abort)
// on the Switch software keyboard (libounce swkbd). The game asks for text (the character's
// name) with sceImeDialogInit and polls sceImeDialogGetStatus until it is finished. The text goes
// back as UTF-16 into the game's buffer, as on PS4.
#define IME_ERROR_NOT_INITIALIZED ((int32_t)0x80ED0001)
#define IME_ERROR_BUSY ((int32_t)0x80ED0002)
#define IME_ERROR_PARAM ((int32_t)0x80ED0003)
enum { IME_STATUS_NONE = 0, IME_STATUS_RUNNING = 1, IME_STATUS_FINISHED = 2 };
enum { IME_END_OK = 0, IME_END_CANCELED = 1, IME_END_ABORTED = 2 };
enum { IME_TEXT_MAX = 2048 };

typedef struct {
    int32_t user_id;
    uint32_t type;
    uint64_t supported_languages;
    uint32_t enter_label, input_method;
    uint64_t filter;
    uint32_t option, max_text_length;
    uint16_t *input_text_buffer;
    float posx, posy;
    uint32_t horizontal_alignment, vertical_alignment;
    const uint16_t *placeholder;
    const uint16_t *title;
    int8_t reserved[16];
} ImeDialogParam;
_Static_assert(sizeof(ImeDialogParam) == 0x60, "OrbisImeDialogParam layout");

static pthread_mutex_t ime_lock = PTHREAD_MUTEX_INITIALIZER;
static void ime_step(const char *what, const char *detail)
{
    printf("HLE: IME step: %s%s%s\n", what, detail ? ": " : "", detail ? detail : "");
}
static int ime_status = IME_STATUS_NONE, ime_end = IME_END_OK;
static uint16_t *ime_buffer;
static uint32_t ime_max;
static char ime_title[512], ime_guide[512], ime_initial[IME_TEXT_MAX];

// UTF-16 (guest, bounded) to UTF-8.
static void ime_to_utf8(const uint16_t *in, size_t max_units, char *out, size_t size)
{
    size_t o = 0;
    if (in && guest_readable((uintptr_t)in, 2)) {
        for (size_t i = 0; i < max_units && o + 4 < size && guest_readable((uintptr_t)(in + i), 2); ++i) {
            uint32_t c = in[i];
            if (!c) break;
            if (c >= 0xd800 && c < 0xdc00 && i + 1 < max_units && in[i + 1] >= 0xdc00 && in[i + 1] < 0xe000)
                c = 0x10000 + ((c - 0xd800) << 10) + (in[++i] - 0xdc00);
            if (c < 0x80) out[o++] = (char)c;
            else if (c < 0x800) { out[o++] = (char)(0xc0 | c >> 6); out[o++] = (char)(0x80 | (c & 63)); }
            else if (c < 0x10000) {
                out[o++] = (char)(0xe0 | c >> 12); out[o++] = (char)(0x80 | (c >> 6 & 63));
                out[o++] = (char)(0x80 | (c & 63));
            } else {
                out[o++] = (char)(0xf0 | c >> 18); out[o++] = (char)(0x80 | (c >> 12 & 63));
                out[o++] = (char)(0x80 | (c >> 6 & 63)); out[o++] = (char)(0x80 | (c & 63));
            }
        }
    }
    out[o] = 0;
}

// UTF-8 to UTF-16 into the guest's buffer: at most max_units code units plus the terminator.
static size_t ime_to_utf16(const char *in, uint16_t *out, size_t max_units)
{
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)in;
    while (*p && n < max_units) {
        uint32_t c = *p++;
        if (c >= 0xf0 && p[0] && p[1] && p[2]) { c = (c & 7) << 18 | (p[0] & 63) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if (c >= 0xe0 && p[0] && p[1]) { c = (c & 15) << 12 | (p[0] & 63) << 6 | (p[1] & 63); p += 2; }
        else if (c >= 0xc0 && p[0]) { c = (c & 31) << 6 | (p[0] & 63); p += 1; }
        if (c >= 0x10000) {
            if (n + 2 > max_units) break;
            c -= 0x10000;
            out[n++] = (uint16_t)(0xd800 + (c >> 10));
            out[n++] = (uint16_t)(0xdc00 + (c & 0x3ff));
        } else {
            out[n++] = (uint16_t)c;
        }
    }
    out[n] = 0;
    return n;
}

static void ime_finish(const char *text, int end)
{
    pthread_mutex_lock(&ime_lock);
    if (ime_status == IME_STATUS_RUNNING) {
        if (end == IME_END_OK && ime_buffer) {
            const size_t n = ime_to_utf16(text, ime_buffer, ime_max);
            note_write(ime_buffer, (n + 1) * sizeof(uint16_t));
        }
        ime_end = end;
        ime_status = IME_STATUS_FINISHED;
    }
    pthread_mutex_unlock(&ime_lock);
}

static void *ime_keyboard(void *unused)
{
    (void)unused;
    static char text[IME_TEXT_MAX];
    memset(text, 0, sizeof(text));
#ifdef __SWITCH__
    SwkbdConfig keyboard;
    Result rc = swkbdCreate(&keyboard, 0);
    if (R_SUCCEEDED(rc)) {
        swkbdConfigMakePresetUserName(&keyboard);
        if (ime_title[0]) swkbdConfigSetHeaderText(&keyboard, ime_title);
        if (ime_guide[0]) swkbdConfigSetGuideText(&keyboard, ime_guide);
        swkbdConfigSetInitialText(&keyboard, ime_initial);
        swkbdConfigSetStringLenMax(&keyboard, ime_max);
        ime_step("keyboard opening", NULL);
        rc = swkbdShow(&keyboard, text, sizeof(text));
        ime_step("keyboard returned", R_SUCCEEDED(rc) ? text : "(canceled or failed)");
        swkbdClose(&keyboard);
        ime_step("keyboard closed", NULL);
    }
    printf("HLE: IME keyboard result: 0x%x, text \"%s\"\n", (unsigned)rc, R_SUCCEEDED(rc) ? text : "");
    ime_finish(text, R_SUCCEEDED(rc) ? IME_END_OK : IME_END_CANCELED);
    ime_step("name written back to the game", NULL);
#else
    snprintf(text, sizeof(text), "%s", ime_initial[0] ? ime_initial : "Hunter");
    ime_finish(text, IME_END_OK);
#endif
    return NULL;
}

static int32_t ime_dialog_init(const ImeDialogParam *param, const void *extended)
{
    (void)extended;
    if (!guest_readable((uintptr_t)param, sizeof(*param))) return IME_ERROR_PARAM;
    const ImeDialogParam in = *param;
    if (!in.input_text_buffer || !in.max_text_length ||
        !guest_readable((uintptr_t)in.input_text_buffer, ((size_t)in.max_text_length + 1) * 2))
        return IME_ERROR_PARAM;
    pthread_mutex_lock(&ime_lock);
    if (ime_status != IME_STATUS_NONE) {
        pthread_mutex_unlock(&ime_lock);
        return IME_ERROR_BUSY;
    }
    ime_buffer = in.input_text_buffer;
    ime_max = in.max_text_length < IME_TEXT_MAX - 1 ? in.max_text_length : IME_TEXT_MAX - 1;
    ime_to_utf8(in.title, 256, ime_title, sizeof(ime_title));
    ime_to_utf8(in.placeholder, 256, ime_guide, sizeof(ime_guide));
    ime_to_utf8(in.input_text_buffer, ime_max, ime_initial, sizeof(ime_initial));
    ime_status = IME_STATUS_RUNNING;
    ime_end = IME_END_OK;
    pthread_mutex_unlock(&ime_lock);
    printf("HLE: IME dialog: title \"%s\", text \"%s\", max %u, type %u\n", ime_title, ime_initial,
           (unsigned)ime_max, (unsigned)in.type);
    // The keyboard runs here, on the game's calling thread, which waits for it: the game does not
    // render while the applet has the screen. GetStatus then reports it finished.
    ime_keyboard(NULL);
    return 0;
}

static int32_t ime_dialog_get_status(void)
{
    pthread_mutex_lock(&ime_lock);
    const int s = ime_status;
    pthread_mutex_unlock(&ime_lock);
    return s;
}

static int32_t ime_dialog_get_result(int32_t *result)
{
    if (!guest_readable((uintptr_t)result, 4)) return IME_ERROR_PARAM;
    pthread_mutex_lock(&ime_lock);
    const int s = ime_status, end = ime_end;
    pthread_mutex_unlock(&ime_lock);
    if (s != IME_STATUS_FINISHED) return IME_ERROR_NOT_INITIALIZED;
    // Only the end status is written: the game's result struct has 24 bytes before its stack
    // guard (Bloodborne's status wrapper, 0x2903df0), so the 52-byte documented layout would
    // overwrite the guard and saved registers.
    result[0] = end;
    note_write(result, 4);
    ime_step("game read the result", end == IME_END_OK ? "ok" : "canceled");
    return 0;
}

static int32_t ime_dialog_term(void)
{
    pthread_mutex_lock(&ime_lock);
    const int s = ime_status;
    if (s != IME_STATUS_RUNNING) ime_status = IME_STATUS_NONE;
    pthread_mutex_unlock(&ime_lock);
    if (s == IME_STATUS_NONE) return IME_ERROR_NOT_INITIALIZED;
    if (s != IME_STATUS_RUNNING) ime_step("game closed the dialog", NULL);
    return s == IME_STATUS_RUNNING ? IME_ERROR_BUSY : 0;
}

static int32_t ime_dialog_abort(void)
{
    ime_finish("", IME_END_ABORTED);
    return 0;
}
