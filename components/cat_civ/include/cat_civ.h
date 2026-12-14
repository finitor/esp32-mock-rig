/*
 * cat_civ: Icom CI-V protocol core for the mock radio.
 *
 * Portable C with no ESP-IDF dependencies. Bytes in through civ_feed(),
 * reply bytes out through a callback. Everything that differs between
 * radios lives in a personality (civ_rig_t); this core never names a radio.
 *
 * The core also keeps the radio's state, and the front panel works on it
 * through the CI-V commands (civ_local). A radio whose own CAT is lines of
 * text and not CI-V uses both: its personality has a text handler, which
 * turns each line into changes of the same state (see civ_rig_t.text). Such
 * a radio does not answer CI-V on the wire; only the private address, the
 * device's own controls, still does.
 */
#ifndef CAT_CIV_H
#define CAT_CIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CIV_PREAMBLE 0xFE
#define CIV_END      0xFD
#define CIV_OK       0xFB
#define CIV_NG       0xFA

#define CIV_MAX_FRAME  64 /* longest frame accepted or sent, FE FE ... FD */
#define CIV_MAX_LEVELS 32
#define CIV_MAX_FUNCS  32
#define CIV_MAX_METERS 16
#define CIV_MAX_SETTINGS 8
#define CIV_MAX_REGS     96 /* a text radio's own state: civ.reg */

/* A mode CI-V has no number for. Not an Icom code: it exists only inside the
 * mock, for personalities whose CAT is not CI-V. */
#define CIV_MODE_C4FM 0x80

typedef struct civ civ_t;

/* One received command, already stripped of preamble and terminator. */
typedef struct {
    uint8_t to;          /* radio address the controller used */
    uint8_t from;        /* controller address */
    uint8_t cmd;
    const uint8_t *data; /* bytes after cmd: sub-command first, if any */
    size_t len;
} civ_frame_t;

typedef struct {
    uint64_t lo_hz, hi_hz;
} civ_range_t;

/* A 0x14 level, 0x15 meter or 0x16 function the radio has.
 *
 * name and choices are for the front panel (the web console's picture of the
 * radio) and change nothing over CAT. name is what the panel calls the item.
 * choices names a function's values from 00 up, with '|' between them:
 * "off|fast|mid|slow". An empty name is a value the panel does not offer.
 * NULL is a plain switch, off and on. Only values with a source behind them
 * are named: CAT stores any byte, and the panel shows one it has no name for
 * as a number. */
typedef struct {
    uint8_t sub;
    uint16_t initial;
    const char *name;
    const char *choices;
} civ_item_t;

/* A 1A 05 menu setting with a one-byte value. item is the two item-number
 * bytes as sent: 1A 05 01 19 is item 0x0119. max and initial are the value
 * byte as sent (BCD); values run 00..max. */
typedef struct {
    uint16_t item;
    uint8_t max;
    uint8_t initial;
} civ_setting_t;

/* Optional commands. A radio without the capability answers NG. */
enum {
    CIV_CAP_X25_X26   = 1u << 0, /* 25/26: per-VFO frequency and mode */
    CIV_CAP_DATA_MODE = 1u << 1, /* 1A 06: data mode flag */
    CIV_CAP_VFO_EQUAL = 1u << 2, /* 07 A0: copy selected VFO to the other */
    CIV_CAP_DUPLEX    = 1u << 3, /* 0F 10..12: simplex / DUP- / DUP+ */
    CIV_CAP_POWER     = 1u << 4, /* 18: power off / on */
    CIV_CAP_TUNER     = 1u << 5, /* 1C 01: antenna tuner */
    CIV_CAP_RIT       = 1u << 6, /* 21: RIT / delta-TX */
    CIV_CAP_FILTER_BW = 1u << 7, /* 1A 03: IF filter width */
    CIV_CAP_ATT       = 1u << 8, /* 11: attenuator */
    CIV_CAP_TS        = 1u << 9, /* 10: tuning step */
};

/* What a personality's extra handler did with a command. */
typedef enum {
    CIV_PASS = 0, /* not mine: let the core handle it */
    CIV_DONE,     /* handled, reply already sent (or deliberately none) */
} civ_result_t;

/* A radio personality. All of it is constant data plus one optional hook. */
typedef struct civ_rig {
    const char *name;
    int hamlib_model;
    uint8_t default_addr;

    const uint8_t *id; /* data bytes of the 19 00 reply, after "19 00" */
    size_t id_len;

    const uint8_t *modes; /* mode bytes the radio accepts */
    size_t n_modes;
    uint8_t max_filter; /* filters are 1..max_filter */

    const civ_range_t *rx; /* frequencies the radio accepts */
    size_t n_rx;
    const civ_range_t *tx; /* frequencies it will transmit on */
    size_t n_tx;

    const civ_item_t *levels; /* 14 xx */
    size_t n_levels;
    const civ_item_t *meters; /* 15 xx */
    size_t n_meters;
    const civ_item_t *funcs; /* 16 xx */
    size_t n_funcs;
    const civ_setting_t *settings; /* 1A 05 xx xx; anything not listed answers NG */
    size_t n_settings;

    uint32_t caps;

    /* The byte 11 carries for the attenuator switched in, for the front
     * panel's switch. 0: the panel shows the byte and does not set it. */
    uint8_t att_on;

    /* Power-up state. */
    uint64_t init_freq[2];
    uint8_t init_mode;
    uint8_t init_filter;
    bool init_data;
    uint8_t init_filter_bw; /* 1A 03 width index, as the BCD byte on the wire */

    /* Radio-specific commands, tried before the core. May be NULL. */
    civ_result_t (*extra)(civ_t *c, const civ_frame_t *f);

    /* For a radio whose CAT is lines of text. NULL: the radio speaks CI-V.
     *
     * text gets each line received, without text_end, which ends it. It is
     * not terminated with a zero. Control characters between lines are left
     * out. It answers with civ_send_text(), and counts a line taken in
     * silence in frames_ok itself. extra then sees only the front panel's
     * commands (civ_local). */
    void (*text)(civ_t *c, const char *line, size_t len);
    char text_end;
    const void *text_tables; /* the text protocol's own tables */

    /* Called last when the radio is switched on, with everything else at its
     * power-up state and civ.reg all zero. May be NULL. */
    void (*power_up)(civ_t *c);
} civ_rig_t;

typedef struct {
    uint64_t freq;
    uint8_t mode;
    uint8_t filter;
    bool data;
} civ_vfo_t;

typedef void (*civ_tx_fn)(void *ctx, const uint8_t *bytes, size_t len);
typedef void (*civ_ptt_fn)(void *ctx, bool on);

/* Handler for frames sent to the private address (see civ_set_private).
 * It must answer every frame itself, with civ_reply(), civ_reply_ok() or
 * civ_reply_ng(). */
typedef void (*civ_private_fn)(civ_t *c, const civ_frame_t *f, void *ctx);

struct civ {
    const civ_rig_t *rig;
    civ_tx_fn tx;
    civ_ptt_fn on_ptt;
    void *ctx;

    civ_private_fn private_fn; /* NULL: every address is the radio */
    void *private_ctx;
    uint8_t private_addr;

    /* receive framing */
    uint8_t rx[CIV_MAX_FRAME];
    size_t rx_len;
    uint8_t preamble; /* consecutive FE seen */
    bool in_frame;
    bool overflow;

    /* the line being received, for a radio that takes text */
    char text[CIV_MAX_FRAME];
    size_t text_len;
    bool text_overflow;

    /* a command run by civ_local(): its reply is noted here and not sent */
    bool local;
    bool local_replied;
    bool local_ok;

    /* radio state */
    civ_vfo_t vfo[2];
    uint8_t sel; /* selected VFO, 0 = A */
    bool split;
    uint8_t duplex; /* 0x10 simplex, 0x11 DUP-, 0x12 DUP+ */
    bool ptt;       /* keyed by CAT (1C 00) */
    bool ptt_other; /* keyed by something else: civ_set_ptt() */
    bool power;
    uint8_t tuner;
    uint8_t att;
    uint8_t ts;
    uint8_t filter_bw;
    bool rit_on;
    int16_t rit_hz;
    uint16_t level[CIV_MAX_LEVELS];
    uint16_t meter[CIV_MAX_METERS];
    uint16_t func[CIV_MAX_FUNCS];
    uint8_t setting[CIV_MAX_SETTINGS];
    uint16_t reg[CIV_MAX_REGS]; /* whatever else a text radio keeps */

    /* counters, for tests and diagnostics */
    uint32_t frames_ok;
    uint32_t frames_ng;
    uint32_t frames_dropped;
};

/* Reset to the personality's power-up state. tx must not be NULL. */
void civ_init(civ_t *c, const civ_rig_t *rig, civ_tx_fn tx, civ_ptt_fn on_ptt, void *ctx);

/* Become another radio: its power-up state replaces the present one, as if
 * the first had been switched off and the second on. If CAT was keying, PTT
 * is released (on_ptt is called). The callbacks, the private address, PTT
 * from other sources (civ_set_ptt) and the frame counters stay, and so does
 * a frame part-way through being received. */
void civ_set_rig(civ_t *c, const civ_rig_t *rig);

/* Take one address away from the radio. Frames sent to addr go to fn and
 * nowhere else; every other address is still answered as the radio. For
 * controls that belong to the device rather than to the radio it imitates.
 * Call after civ_init(), which clears it. fn NULL gives the address back. */
void civ_set_private(civ_t *c, uint8_t addr, civ_private_fn fn, void *ctx);

/* Feed received serial bytes. Replies are sent from inside this call. */
void civ_feed(civ_t *c, const uint8_t *bytes, size_t len);

/* State other modules need. civ_ptt() is what 1C 00 reads: transmitting,
 * whichever source keyed it. */
bool civ_ptt(const civ_t *c);
uint64_t civ_rx_freq(const civ_t *c); /* selected VFO */
uint64_t civ_tx_freq(const civ_t *c); /* the other VFO when split */
const civ_vfo_t *civ_selected_vfo(const civ_t *c);

/* Whether a source other than CAT (control line, VOX) is keying the radio,
 * so that 1C 00 reads true. It is kept apart from CAT's own PTT: neither
 * clears the other, and on_ptt is not called. */
void civ_set_ptt(civ_t *c, bool on);

/* Drive a 15 xx meter (for example the S-meter from the audio engine). */
bool civ_set_meter(civ_t *c, uint8_t sub, uint16_t value);

/* Tune a VFO (0 = A). False, and nothing changed, if the radio does not
 * cover the frequency. */
bool civ_set_freq(civ_t *c, int vfo, uint64_t hz);

/* Whether a 15 xx item is a status of one byte, 00 or 01 (squelch open, tone
 * squelch open, overflow), and not a meter of 0000 to 0255. */
bool civ_meter_is_status(uint8_t sub);

/* ---- the front panel ---------------------------------------------------
 *
 * What an operator does at the radio itself. A change made there goes
 * through the same code as a command from CAT, so both keep the same rules
 * and a controller reads back exactly what the panel set.
 */

/* Run one command as if a controller had sent it, with nothing going out on
 * the serial port: cmd is the command byte and data what follows it, as in
 * civ_frame_t. True if the radio took it (it would have answered FB, or with
 * data); false if it would have answered FA, or not at all. The frame
 * counters do not count it. Like civ_feed(), not to be run at the same time
 * as anything else that uses c. */
bool civ_local(civ_t *c, uint8_t cmd, const uint8_t *data, size_t len);

/* A number that changes when the radio's state does (frequencies, modes,
 * levels, functions, meters and the rest of what CAT can read back, and
 * which radio it is), and stays the same while it does not, however many
 * commands arrive. For a display to know when to read the state again. */
uint32_t civ_state_hash(const civ_t *c);

/* Whether the radio would transmit on this frequency. */
bool civ_in_tx_range(const civ_t *c, uint64_t hz);

/* ---- helpers for personalities --------------------------------------- */

/* Reply FB / FA to the command in f. */
void civ_reply_ok(civ_t *c, const civ_frame_t *f);
void civ_reply_ng(civ_t *c, const civ_frame_t *f);

/* Reply with a data frame: FE FE <from> <to> <payload...> FD.
 * payload starts with the command byte. Nothing is sent if the frame would
 * be longer than CIV_MAX_FRAME. */
void civ_reply(civ_t *c, const civ_frame_t *f, const uint8_t *payload, size_t len);

/* Send a line of text as it is given, its end included: for a text handler.
 * ok says whether it counts as a command answered or one refused. */
void civ_send_text(civ_t *c, const char *line, size_t len, bool ok);

/* Frequency BCD, least significant byte first (CI-V wire order). */
bool civ_bcd_le_to_u64(const uint8_t *bcd, size_t nbytes, uint64_t *out);
void civ_u64_to_bcd_le(uint64_t v, uint8_t *bcd, size_t nbytes);

/* Level / meter BCD, most significant byte first: 0255 -> 02 55. */
bool civ_bcd_be_to_u16(const uint8_t *bcd, size_t nbytes, uint16_t *out);
void civ_u16_to_bcd_be(uint16_t v, uint8_t *bcd, size_t nbytes);

#ifdef __cplusplus
}
#endif

#endif /* CAT_CIV_H */
