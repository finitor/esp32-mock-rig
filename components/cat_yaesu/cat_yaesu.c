/*
 * cat_yaesu: Yaesu's ASCII CAT protocol. See cat_yaesu.h.
 *
 * Nothing in this file is specific to one radio: its tables come through
 * civ_rig_t.text_tables.
 */
#include "cat_yaesu.h"

#include <stdio.h>
#include <string.h>

#define RIT_MAX_HZ 9999

/* The state's own numbers for a repeater shift (CI-V 0F). */
#define SHIFT_NONE  0x10
#define SHIFT_MINUS 0x11
#define SHIFT_PLUS  0x12

/* A mode's register: its width, and this bit when it is narrow. */
#define MODE_NARROW 0x100u

#define FILTER_WIDE   1
#define FILTER_NARROW 2

/* The meters, by their numbers in the radio's table (CI-V 15 xx). */
enum {
    METER_SQUELCH = 0x01,
    METER_S = 0x02,
    METER_PO = 0x11,
    METER_SWR = 0x12,
    METER_ALC = 0x13,
    METER_COMP = 0x14,
    METER_VDD = 0x15,
    METER_ID = 0x16,
};

static const yaesu_tables_t *tables(const civ_t *c)
{
    return c->rig->text_tables;
}

/* ---- answers ---------------------------------------------------------- */

static void refuse(civ_t *c) { civ_send_text(c, "?;", 2, false); }

/* A command that sets something is not answered. */
static void taken(civ_t *c) { c->frames_ok++; }

static void taken_if(civ_t *c, bool ok)
{
    if (ok) taken(c);
    else refuse(c);
}

/* <head><value in so many digits>; */
static void answer(civ_t *c, const char *head, unsigned value, int digits)
{
    char out[32];
    int n = snprintf(out, sizeof out, "%s%0*u;", head, digits, value);
    if (n > 0 && (size_t)n < sizeof out) civ_send_text(c, out, (size_t)n, true);
}

/* ---- reading parameters ----------------------------------------------- */

static bool digits_to_u32(const char *s, size_t n, uint32_t *out)
{
    uint32_t v = 0;
    if (n == 0 || n > 9) return false;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return true;
}

static bool is(const char *line, size_t len, const char *what)
{
    return len == strlen(what) && memcmp(line, what, len) == 0;
}

/* "0" or "1", the whole of a parameter. */
static bool on_off(const char *p, size_t n, bool *on)
{
    if (n != 1 || (p[0] != '0' && p[0] != '1')) return false;
    *on = p[0] == '1';
    return true;
}

/* ---- items ------------------------------------------------------------- */

static int find_sub(const civ_item_t *items, size_t n, size_t cap, uint8_t sub)
{
    for (size_t i = 0; i < n && i < cap; i++)
        if (items[i].sub == sub) return (int)i;
    return -1;
}

/* Where the item's value is, or NULL if the radio's tables lack it. */
static uint16_t *item_cell(civ_t *c, const yaesu_item_t *it)
{
    int i;
    switch (it->store) {
    case YAESU_LEVEL:
        i = find_sub(c->rig->levels, c->rig->n_levels, CIV_MAX_LEVELS, it->sub);
        return i < 0 ? NULL : &c->level[i];
    case YAESU_FUNC:
        i = find_sub(c->rig->funcs, c->rig->n_funcs, CIV_MAX_FUNCS, it->sub);
        return i < 0 ? NULL : &c->func[i];
    default: {
        size_t at = YAESU_REG_ITEMS + (size_t)(it - tables(c)->items);
        return at < CIV_MAX_REGS ? &c->reg[at] : NULL;
    }
    }
}

static int item_get(const yaesu_item_t *it, uint16_t cell)
{
    int span = it->hi - it->lo;
    int v = it->store == YAESU_LEVEL ? (cell * span + 127) / 255 : cell;
    return it->lo + (v > span ? span : v);
}

static uint16_t item_cell_of(const yaesu_item_t *it, int value)
{
    int span = it->hi - it->lo;
    int v = value - it->lo;
    if (it->store == YAESU_LEVEL && span > 0) v = (v * 255 + span / 2) / span;
    return (uint16_t)v;
}

/* The value of an item by its command, 0 if there is none. */
static int item_value(civ_t *c, const char *cmd)
{
    const yaesu_tables_t *t = tables(c);
    for (size_t i = 0; i < t->n_items; i++) {
        if (strcmp(t->items[i].cmd, cmd) != 0) continue;
        const uint16_t *cell = item_cell(c, &t->items[i]);
        return cell ? item_get(&t->items[i], *cell) : 0;
    }
    return 0;
}

static void item_command(civ_t *c, const yaesu_item_t *it, const char *p, size_t n)
{
    uint16_t *cell = item_cell(c, it);
    if (!cell) {
        refuse(c);
        return;
    }
    if (n == 0) {
        int v = item_get(it, *cell);
        char head[8];
        snprintf(head, sizeof head, "%s%s", it->cmd, !it->is_signed ? "" : v < 0 ? "-" : "+");
        answer(c, head, (unsigned)(v < 0 ? -v : v), it->digits);
        return;
    }

    bool minus = false;
    if (it->is_signed) {
        if (p[0] != '+' && p[0] != '-') {
            refuse(c);
            return;
        }
        minus = p[0] == '-';
        p++;
        n--;
    }
    uint32_t mag;
    if (n != it->digits || n > 5 || !digits_to_u32(p, n, &mag)) {
        refuse(c);
        return;
    }
    int v = minus ? -(int)mag : (int)mag;
    if (v < it->lo || v > it->hi || (it->step > 1 && v % it->step != 0)) {
        refuse(c);
        return;
    }
    *cell = item_cell_of(it, v);
    taken(c);
}

/* ---- modes ---------------------------------------------------------------
 *
 * The state has a mode, a data flag and a filter; here they are one code, and
 * the filter is 1 for wide and 2 for narrow. Each mode remembers whether it
 * was narrow and how wide.
 */

static const yaesu_mode_t *mode_find(const civ_t *c, uint8_t mode, bool data, uint8_t filter)
{
    const yaesu_tables_t *t = tables(c);
    for (size_t i = 0; i < t->n_modes; i++) {
        const yaesu_mode_t *m = &t->modes[i];
        if (m->mode == mode && m->data == data && (m->filter == 0 || m->filter == filter)) return m;
    }
    return NULL;
}

static const yaesu_mode_t *mode_of(const civ_t *c, int vfo)
{
    const civ_vfo_t *v = &c->vfo[vfo];
    const yaesu_mode_t *m = mode_find(c, v->mode, v->data, v->filter);
    return m ? m : &tables(c)->modes[0];
}

static uint16_t *mode_reg(civ_t *c, const yaesu_mode_t *m)
{
    return &c->reg[YAESU_REG_MODES + (size_t)(m - tables(c)->modes)];
}

static unsigned mode_width(civ_t *c, const yaesu_mode_t *m)
{
    return *mode_reg(c, m) & 0xFFu;
}

/* The front panel shows the width in use as two digits. */
static void show_width(civ_t *c)
{
    unsigned w = mode_width(c, mode_of(c, 0));
    c->filter_bw = (uint8_t)(((w / 10) << 4) | (w % 10));
}

static void mode_set(civ_t *c, const yaesu_mode_t *m)
{
    civ_vfo_t *v = &c->vfo[0];
    v->mode = m->mode;
    v->data = m->data;
    v->filter = m->filter ? m->filter : (*mode_reg(c, m) & MODE_NARROW) ? FILTER_NARROW : FILTER_WIDE;
    show_width(c);
}

/* Narrow or wide: a switch of its own in some modes, another mode in others
 * (FM and FM-N). False if this mode has no such width. */
static bool narrow_set(civ_t *c, bool narrow)
{
    const uint8_t filter = narrow ? FILTER_NARROW : FILTER_WIDE;
    const yaesu_mode_t *m = mode_find(c, c->vfo[0].mode, c->vfo[0].data, filter);
    if (!m) return false;
    if (m->filter == 0) {
        uint16_t *reg = mode_reg(c, m);
        *reg = (uint16_t)((*reg & ~MODE_NARROW) | (narrow ? MODE_NARROW : 0u));
    }
    mode_set(c, m);
    return true;
}

static void cmd_mode(civ_t *c, const char *p, size_t n)
{
    if (n == 1 && p[0] == '0') {
        const char out[5] = {'M', 'D', '0', mode_of(c, 0)->code, ';'};
        civ_send_text(c, out, sizeof out, true);
        return;
    }
    if (n == 2 && p[0] == '0') {
        const yaesu_tables_t *t = tables(c);
        for (size_t i = 0; i < t->n_modes; i++) {
            if (t->modes[i].code != p[1]) continue;
            mode_set(c, &t->modes[i]);
            taken(c);
            return;
        }
    }
    refuse(c);
}

static void cmd_narrow(civ_t *c, const char *p, size_t n)
{
    bool on;
    if (n == 1 && p[0] == '0') {
        answer(c, "NA0", c->vfo[0].filter == FILTER_NARROW ? 1 : 0, 1);
    } else if (n == 2 && p[0] == '0' && on_off(&p[1], 1, &on)) {
        /* In a mode with no narrow form (C4FM, DATA-FM) it changes nothing,
         * and is taken: Hamlib ends every change to C4FM with NA01. */
        (void)narrow_set(c, on);
        taken(c);
    } else {
        refuse(c);
    }
}

static void cmd_width(civ_t *c, const char *p, size_t n)
{
    const yaesu_mode_t *m = mode_of(c, 0);
    uint32_t w;
    if (n == 1 && p[0] == '0') {
        answer(c, "SH0", mode_width(c, m), 2);
    } else if (n == 3 && p[0] == '0' && digits_to_u32(&p[1], 2, &w) && w <= m->width_max) {
        uint16_t *reg = mode_reg(c, m);
        *reg = (uint16_t)((*reg & ~0xFFu) | w);
        show_width(c);
        taken(c);
    } else {
        refuse(c);
    }
}

/* ---- the VFOs ------------------------------------------------------------ */

static void cmd_freq(civ_t *c, int vfo, const char *p, size_t n)
{
    uint32_t hz;
    if (n == 0) answer(c, vfo ? "FB" : "FA", (unsigned)c->vfo[vfo].freq, 9);
    else taken_if(c, n == 9 && digits_to_u32(p, 9, &hz) && civ_set_freq(c, vfo, hz));
}

/* Memories hold nothing here, so BS does not bring back what was last used
 * on a band: it tunes to one frequency in it and leaves the mode alone. */
static void cmd_band(civ_t *c, const char *p, size_t n)
{
    uint32_t band;
    bool ok = n == 2 && digits_to_u32(p, 2, &band) && band < YAESU_BANDS && tables(c)->band_hz[band] != 0 &&
              !c->split; /* Hamlib: the band stack does not work in split */
    taken_if(c, ok && civ_set_freq(c, 0, tables(c)->band_hz[band]));
}

static bool is_fm(const civ_t *c, int vfo)
{
    return c->vfo[vfo].mode == 0x05 || c->vfo[vfo].mode == CIV_MODE_C4FM;
}

static unsigned shift_code(const civ_t *c)
{
    return c->duplex == SHIFT_PLUS ? 1 : c->duplex == SHIFT_MINUS ? 2 : 0;
}

/* IF and OI: channel, frequency, clarifier, its two switches, mode, VFO or
 * memory, tone mode, 00, shift. */
static void cmd_info(civ_t *c, const char *cmd, int vfo)
{
    char out[40];
    int rit = c->rit_hz;
    int n = snprintf(out, sizeof out, "%.2s001%09u%c%04u%c%c%c0%d00%u;", cmd, (unsigned)c->vfo[vfo].freq,
                     rit < 0 ? '-' : '+', (unsigned)(rit < 0 ? -rit : rit), c->rit_on ? '1' : '0',
                     c->reg[YAESU_REG_XT] ? '1' : '0', mode_of(c, vfo)->code, item_value(c, "CT0"),
                     is_fm(c, vfo) ? shift_code(c) : 0u);
    if (n > 0 && (size_t)n < sizeof out) civ_send_text(c, out, (size_t)n, true);
}

static void cmd_shift(civ_t *c, const char *p, size_t n)
{
    static const uint8_t shifts[] = {SHIFT_NONE, SHIFT_PLUS, SHIFT_MINUS};
    if (n == 1 && p[0] == '0') {
        answer(c, "OS0", shift_code(c), 1);
    } else if (n == 2 && p[0] == '0' && p[1] >= '0' && p[1] <= '2' && is_fm(c, 0)) {
        c->duplex = shifts[p[1] - '0'];
        taken(c);
    } else {
        refuse(c);
    }
}

/* RC, and RU and RD with hertz to move by. */
static void cmd_clarifier(civ_t *c, char what, const char *p, size_t n)
{
    uint32_t hz;
    if (what == 'C' && n == 0) {
        c->rit_hz = 0;
    } else if (what != 'C' && n == 4 && digits_to_u32(p, 4, &hz)) {
        int v = c->rit_hz + (what == 'U' ? (int)hz : -(int)hz);
        c->rit_hz = (int16_t)(v > RIT_MAX_HZ ? RIT_MAX_HZ : v < -RIT_MAX_HZ ? -RIT_MAX_HZ : v);
    } else {
        refuse(c);
        return;
    }
    taken(c);
}

/* ---- transmitting ---------------------------------------------------------- */

static void key(civ_t *c, size_t which, bool on)
{
    c->reg[which] = on;
    const uint8_t d[2] = {0x00, (uint8_t)(c->reg[YAESU_REG_CAT_TX] || c->reg[YAESU_REG_MOX] ? 0x01 : 0x00)};
    civ_local(c, 0x1C, d, sizeof d);
}

static void cmd_tx(civ_t *c, const char *p, size_t n)
{
    bool on;
    if (n == 0) { /* 1: keyed by TX1; 2: by anything else */
        answer(c, "TX", c->reg[YAESU_REG_CAT_TX] ? 1 : civ_ptt(c) ? 2 : 0, 1);
    } else if (on_off(p, n, &on)) {
        key(c, YAESU_REG_CAT_TX, on);
        taken(c);
    } else {
        refuse(c);
    }
}

/* ---- meters and status -------------------------------------------------------- */

static unsigned meter(const civ_t *c, uint8_t sub)
{
    int i = find_sub(c->rig->meters, c->rig->n_meters, CIV_MAX_METERS, sub);
    return i < 0 ? 0 : c->meter[i] > 255 ? 255 : c->meter[i];
}

static void cmd_meter(civ_t *c, const char *p, size_t n)
{
    static const uint8_t by_number[] = {0, METER_S, 0, METER_COMP, METER_ALC, METER_PO, METER_SWR, METER_ID, METER_VDD};
    static const uint8_t by_switch[] = {METER_COMP, METER_ALC, METER_PO, METER_SWR, METER_ID, METER_VDD}; /* MS */
    if (n != 1 || p[0] < '0' || p[0] > '8') {
        refuse(c);
        return;
    }
    uint8_t sub = by_number[p[0] - '0'];
    if (!sub) sub = by_switch[item_value(c, "MS") % 6]; /* 0 and 2: the meter the panel shows */
    const char head[4] = {'R', 'M', p[0], '\0'};
    answer(c, head, meter(c, sub), 3);
}

static void cmd_radio_info(civ_t *c, const char *p, size_t n)
{
    bool tx = civ_ptt(c), on = false;
    switch (n == 1 ? p[0] : '\0') {
    case '0': /* high SWR */
    case '3': /* recording */
    case '4': /* playing */
        break;
    case '5':
        on = tx && !c->split;
        break;
    case '6':
        on = tx && c->split;
        break;
    case '7':
        on = !tx;
        break;
    case 'A':
        on = tx;
        break;
    default:
        refuse(c);
        return;
    }
    const char head[4] = {'R', 'I', p[0], '\0'};
    answer(c, head, on ? 1 : 0, 1);
}

/* ---- the commands ---------------------------------------------------------------- */

/* A switch kept in a bool: "RT" reads, "RT1" sets. */
static void cmd_switch(civ_t *c, const char *head, const char *p, size_t n, bool *value)
{
    if (n == 0) answer(c, head, *value ? 1 : 0, 1);
    else taken_if(c, on_off(p, n, value));
}

#define CODE(a, b) ((unsigned)(a) << 8 | (unsigned)(b))

/* The commands that are not items. False if this is none of them. */
static bool special(civ_t *c, const char *s, size_t len)
{
    const char *p = &s[2];
    size_t n = len - 2;
    bool on;

    switch (CODE(s[0], s[1])) {
    case CODE('F', 'A'):
        cmd_freq(c, 0, p, n);
        return true;
    case CODE('F', 'B'):
        cmd_freq(c, 1, p, n);
        return true;
    case CODE('I', 'F'):
    case CODE('O', 'I'):
        if (n == 0) cmd_info(c, s, s[0] == 'O' ? 1 : 0);
        else refuse(c);
        return true;
    case CODE('I', 'D'):
        if (n == 0) {
            char out[16];
            int l = snprintf(out, sizeof out, "ID%s;", tables(c)->id);
            civ_send_text(c, out, (size_t)l, true);
        } else {
            refuse(c);
        }
        return true;
    case CODE('M', 'D'):
        cmd_mode(c, p, n);
        return true;
    case CODE('N', 'A'):
        cmd_narrow(c, p, n);
        return true;
    case CODE('S', 'H'):
        cmd_width(c, p, n);
        return true;
    case CODE('F', 'T'): /* set with 2 (VFO-A) or 3 (VFO-B), read as 0 or 1 */
        if (n == 0) {
            answer(c, "FT", c->split ? 1 : 0, 1);
        } else if (is(p, n, "2") || is(p, n, "3")) {
            c->split = p[0] == '3';
            taken(c);
        } else {
            refuse(c);
        }
        return true;
    case CODE('A', 'B'):
    case CODE('B', 'A'):
        if (n == 0) {
            int to = s[0] == 'A' ? 1 : 0;
            c->vfo[to] = c->vfo[to ^ 1];
            show_width(c);
        }
        taken_if(c, n == 0);
        return true;
    case CODE('S', 'V'):
        if (n == 0) {
            civ_vfo_t t = c->vfo[0];
            c->vfo[0] = c->vfo[1];
            c->vfo[1] = t;
            show_width(c);
        }
        taken_if(c, n == 0);
        return true;
    case CODE('B', 'S'):
        cmd_band(c, p, n);
        return true;
    case CODE('T', 'X'):
        cmd_tx(c, p, n);
        return true;
    case CODE('M', 'X'):
        if (n == 0) {
            answer(c, "MX", c->reg[YAESU_REG_MOX], 1);
        } else if (on_off(p, n, &on)) {
            key(c, YAESU_REG_MOX, on);
            taken(c);
        } else {
            refuse(c);
        }
        return true;
    case CODE('P', 'S'):
        cmd_switch(c, "PS", p, n, &c->power);
        return true;
    case CODE('R', 'T'):
        cmd_switch(c, "RT", p, n, &c->rit_on);
        return true;
    case CODE('X', 'T'):
        on = c->reg[YAESU_REG_XT] != 0;
        cmd_switch(c, "XT", p, n, &on);
        c->reg[YAESU_REG_XT] = on;
        return true;
    case CODE('R', 'C'):
    case CODE('R', 'U'):
    case CODE('R', 'D'):
        cmd_clarifier(c, s[1], p, n);
        return true;
    case CODE('A', 'C'): /* read with no parameter, unlike the rest with a fixed 0 */
        if (n == 0) {
            answer(c, "AC00", c->tuner ? 1 : 0, 1);
        } else if (n == 3 && p[0] == '0' && p[1] == '0' && p[2] >= '0' && p[2] <= '2') {
            c->tuner = p[2] != '0'; /* 2 starts tuning, which is over at once */
            taken(c);
        } else {
            refuse(c);
        }
        return true;
    case CODE('R', 'A'):
        if (is(p, n, "0")) {
            answer(c, "RA0", c->att ? 1 : 0, 1);
        } else if (n == 2 && p[0] == '0' && on_off(&p[1], 1, &on)) {
            c->att = on ? c->rig->att_on : 0;
            taken(c);
        } else {
            refuse(c);
        }
        return true;
    case CODE('O', 'S'):
        cmd_shift(c, p, n);
        return true;
    case CODE('S', 'M'):
        if (is(p, n, "0")) answer(c, "SM0", meter(c, METER_S), 3);
        else refuse(c);
        return true;
    case CODE('R', 'M'):
        cmd_meter(c, p, n);
        return true;
    case CODE('B', 'Y'):
        if (n == 0) answer(c, meter(c, METER_SQUELCH) ? "BY1" : "BY0", 0, 1);
        else refuse(c);
        return true;
    case CODE('R', 'I'):
        cmd_radio_info(c, p, n);
        return true;
    case CODE('R', 'S'): /* not in the menu */
    case CODE('U', 'L'): /* locked */
        if (n == 0) answer(c, s[0] == 'R' ? "RS" : "UL", 0, 1);
        else refuse(c);
        return true;
    default:
        return false;
    }
}

void yaesu_text(civ_t *c, const char *line, size_t len)
{
    char s[CIV_MAX_FRAME];
    if (len < 2 || len > sizeof s) {
        refuse(c);
        return;
    }
    for (size_t i = 0; i < len; i++) { /* "either lower or upper case" */
        s[i] = line[i] >= 'a' && line[i] <= 'z' ? (char)(line[i] - 'a' + 'A') : line[i];
    }
    if (special(c, s, len)) return;

    const yaesu_tables_t *t = tables(c);
    for (size_t i = 0; i < t->n_items; i++) {
        size_t head = strlen(t->items[i].cmd);
        if (len >= head && memcmp(s, t->items[i].cmd, head) == 0) {
            item_command(c, &t->items[i], &s[head], len - head);
            return;
        }
    }
    refuse(c);
}

/* ---- power-up and the front panel ---------------------------------------------------- */

void yaesu_power_up(civ_t *c)
{
    const yaesu_tables_t *t = tables(c);
    for (size_t i = 0; i < t->n_items; i++) {
        if (t->items[i].store != YAESU_REG) continue;
        uint16_t *cell = item_cell(c, &t->items[i]);
        if (cell) *cell = item_cell_of(&t->items[i], t->items[i].initial);
    }
    for (size_t i = 0; i < t->n_modes && i < YAESU_MAX_MODES; i++) c->reg[YAESU_REG_MODES + i] = t->modes[i].width;
    show_width(c);
}

civ_result_t yaesu_panel(civ_t *c, const civ_frame_t *f)
{
    civ_vfo_t *v = &c->vfo[0];
    bool ok = false;

    if (f->cmd == 0x06 && (f->len == 1 || f->len == 2)) { /* mode, or the same mode and a filter */
        if (f->len == 2 && f->data[0] == v->mode) {
            ok = (f->data[1] == FILTER_WIDE || f->data[1] == FILTER_NARROW) && narrow_set(c, f->data[1] == FILTER_NARROW);
        } else if (f->len == 1) {
            /* The data variant is kept if the new mode has one. */
            const yaesu_mode_t *m = v->data ? mode_find(c, f->data[0], true, FILTER_WIDE) : NULL;
            if (!m) m = mode_find(c, f->data[0], false, FILTER_WIDE);
            if (m) mode_set(c, m);
            ok = m != NULL;
        }
    } else if (f->cmd == 0x1A && f->len == 2 && f->data[0] == 0x06 && f->data[1] <= 0x01) { /* data on or off */
        const yaesu_mode_t *m = mode_find(c, v->mode, f->data[1] == 0x01, FILTER_WIDE);
        if (m) mode_set(c, m);
        ok = m != NULL;
    } else if (f->cmd == 0x07 && f->len == 1 && f->data[0] == 0x01) { /* VFO-B is never the one in use: swap them */
        ok = false;
    } else if (f->cmd == 0x07 && f->len == 1 && (f->data[0] == 0xA0 || f->data[0] == 0xB0)) {
        yaesu_text(c, f->data[0] == 0xA0 ? "AB" : "SV", 2);
        ok = true;
    } else {
        return CIV_PASS;
    }
    if (ok) civ_reply_ok(c, f);
    else civ_reply_ng(c, f);
    return CIV_DONE;
}
