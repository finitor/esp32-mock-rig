/*
 * cat_yaesu: Yaesu's ASCII CAT protocol for the mock radio ("FA014250000;").
 *
 * Portable C with no ESP-IDF dependencies. It sits on cat_civ, which keeps
 * the radio's state, splits the serial port between this protocol and the
 * mock's own controls, and runs the front panel. A personality points
 * civ_rig_t.text, .power_up and .extra at the three functions below and
 * .text_tables at a yaesu_tables_t. This module never names a radio.
 *
 * A command is two letters, parameters of a fixed number of digits, and ';'.
 * Without its value it is a read, answered in the form it is set in. A
 * command that sets something is taken in silence. Whatever is wrong or
 * unknown is answered "?;", as Hamlib has seen these radios do; Yaesu's
 * manual does not say.
 *
 * The commands that only hold a number come from the personality's table of
 * items. The rest, which act on something or whose answer is put together
 * from several things, are here:
 *
 *   AB BA SV      copy and swap the VFOs         FA FB   frequencies
 *   MD0 NA0 SH0   mode, narrow, width            FT      transmitting VFO
 *   IF OI         VFO-A and VFO-B in one answer  ID      identity
 *   TX MX         CAT's key and MOX              PS      power
 *   RT XT RC RU RD  the clarifier                AC RA0 OS0  tuner, attenuator, shift
 *   BS            band                           BY RI RM RS SM0 UL  status and meters
 */
#ifndef CAT_YAESU_H
#define CAT_YAESU_H

#include "cat_civ.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Where an item's value is kept. */
typedef enum {
    YAESU_REG = 0, /* in a register of its own */
    YAESU_LEVEL,   /* the radio's level sub (civ_rig_t.levels), 0..255 there for lo..hi here */
    YAESU_FUNC,    /* the radio's function sub (civ_rig_t.funcs), 0 there for lo here */
} yaesu_store_t;

/* A command that sets or reads one number. */
typedef struct {
    char cmd[6];     /* everything before the value: "KS", "AG0", "BP01", "EX072" */
    uint8_t digits;  /* of the value, the sign not counted */
    bool is_signed;  /* a '+' or '-' comes before the digits */
    uint8_t store;   /* yaesu_store_t */
    uint8_t sub;     /* for YAESU_LEVEL and YAESU_FUNC */
    int16_t lo, hi;  /* hi - lo is at most 255 for a level, so that every value reads back as set */
    uint8_t step;    /* 0 or 1: every value */
    int16_t initial; /* for YAESU_REG; a level and a function have theirs in the radio's tables */
} yaesu_item_t;

/* A mode, as MD0 has it, and what it is in the radio's state. */
typedef struct {
    char code;         /* '1'..'9', 'A'..'E' */
    uint8_t mode;      /* CI-V's mode byte, or CIV_MODE_C4FM */
    bool data;
    uint8_t filter;    /* 1 or 2 if the mode itself is the wide or the narrow one; 0 if NA0 chooses */
    uint8_t width_max; /* the highest width SH0 takes; 0 if the mode has none to choose */
    uint8_t width;     /* SH0 at power-up */
} yaesu_mode_t;

#define YAESU_MAX_MODES 16
#define YAESU_BANDS     17 /* BS00 to BS16 */

/* The registers this module keeps for itself; an item's is YAESU_REG_ITEMS
 * and its place in the table. */
enum {
    YAESU_REG_XT = 0, /* TX clarifier on */
    YAESU_REG_CAT_TX, /* keyed by TX1 */
    YAESU_REG_MOX,    /* keyed by MX1 */
    YAESU_REG_MODES,  /* for each mode, its width and whether it is narrow */
    YAESU_REG_ITEMS = YAESU_REG_MODES + YAESU_MAX_MODES,
};

#define YAESU_MAX_ITEMS (CIV_MAX_REGS - YAESU_REG_ITEMS)

typedef struct {
    const char *id; /* the digits ID answers */
    const yaesu_mode_t *modes;
    size_t n_modes;
    const yaesu_item_t *items;
    size_t n_items;
    uint32_t band_hz[YAESU_BANDS]; /* where BS tunes to; 0: no such band */
} yaesu_tables_t;

/* civ_rig_t.text: one command, without its ';'. */
void yaesu_text(civ_t *c, const char *line, size_t len);

/* civ_rig_t.power_up */
void yaesu_power_up(civ_t *c);

/* civ_rig_t.extra: the front panel's commands, where these radios have rules
 * CI-V does not: a mode and its data variant go together, and VFO-A is always
 * the one in use. */
civ_result_t yaesu_panel(civ_t *c, const civ_frame_t *f);

#ifdef __cplusplus
}
#endif

#endif /* CAT_YAESU_H */
