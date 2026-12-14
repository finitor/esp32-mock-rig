/*
 * rig_ft991a: Yaesu FT-991A personality, on cat_yaesu.
 *
 * Built from documents, not from a radio. Where each part comes from:
 *
 *   [M] Yaesu, "FT-991A CAT Operation Reference Manual" (1612-C): the
 *       commands, their digits and ranges, and the menu table (EX).
 *   [H] Hamlib 4.7.2, rigs/yaesu/ft991.c, ft991.h and newcat.c: what its
 *       FT-991 backend (model 1035; it has none for the FT-991A) sends and
 *       accepts, with its notes on how real radios behave.
 *   [S] Solo's guide to a real FT-991A over USB (docs/radios/ft-991a.md in
 *       that project, tested 2026-12-13): menu defaults from Yaesu's
 *       operating manual, and the settings digital modes need.
 *   [-] No source: the mock's own choice of a value at power-up.
 *
 * Every command, digit count and range below is [M] unless marked. The
 * values at power-up are [-] unless marked: [M] gives none.
 *
 * Known differences from the radio:
 *   - No memories, messages or clock. AM CH MA MC MR MT MW VM QI QR KM KY LM
 *     PB DA DT answer "?;", as do the keys and knobs of the front (BD BU DN
 *     ED EK EU UP ZI) and QS. The radio refuses MC and MR for an empty
 *     channel too [H]. IF and OI always give channel 001.
 *   - EX has the items in the table; any other answers "?;".
 *   - BS tunes to one frequency of the band and leaves the mode alone. The
 *     radio brings back what was last used there.
 *   - AI1 is kept and read back, but nothing is sent unasked.
 *   - The radio refuses some commands in some modes (BC and RL in AM and FM,
 *     MG in RTTY, on Yaesu radios in general [H]). The mock takes them.
 *   - In C4FM an FT-991 was seen to hang on NA0 [H]. The mock answers NA00.
 *   - SH0 takes every width up to the mode's highest, also those [M] lists
 *     for the other of narrow and wide.
 *   - Switched off (PS0), the mock still answers.
 *   - The radio has two serial ports, CAT on the "Enhanced" one [S]. The
 *     mock has one. The menus for audio and PTT sources are only kept: the
 *     mock transmits USB audio in every mode.
 */
#include "rig_ft991a.h"

#include "cat_yaesu.h"

#define KHZ(x) ((uint64_t)(x) * 1000u)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* The modes by the state's own numbers, for the front panel. */
static const uint8_t ft991a_modes[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x07, 0x08, CIV_MODE_C4FM};

/* [H, rx_range_list1]. [M] gives only the ends, 30 kHz and 470 MHz. */
static const civ_range_t ft991a_rx[] = {
    {KHZ(30), KHZ(56000)},
    {KHZ(118000), KHZ(164000)},
    {KHZ(420000), KHZ(470000)},
};

/* Amateur bands, USA limits. [H] gives 1.8 to 54 MHz as one range. */
static const civ_range_t ft991a_tx[] = {
    {KHZ(1800), KHZ(2000)},   {KHZ(3500), KHZ(4000)},     {KHZ(5255), KHZ(5405)},     {KHZ(7000), KHZ(7300)},
    {KHZ(10100), KHZ(10150)}, {KHZ(14000), KHZ(14350)},   {KHZ(18068), KHZ(18168)},   {KHZ(21000), KHZ(21450)},
    {KHZ(24890), KHZ(24990)}, {KHZ(28000), KHZ(29700)},   {KHZ(50000), KHZ(54000)},   {KHZ(144000), KHZ(148000)},
    {KHZ(430000), KHZ(450000)},
};

/* The numbers of levels, meters and functions are the mock's, not Yaesu's:
 * CI-V's where Icom has the same thing, from 70 up where it has not. They
 * join an item of the CAT table to its control on the front panel. */
static const civ_item_t ft991a_levels[] = {
    {0x01, 128, "AF gain", 0},
    {0x02, 255, "RF gain", 0},
    {0x03, 0, "Squelch", 0},
    {0x06, 128, "NR level", 0},
    {0x09, 136, "CW pitch", 0},           /* 700 Hz */
    {0x0A, 255, "Transmit power", 0},     /* 255 = 100 W */
    {0x0B, 128, "Mic gain", 0},
    {0x0C, 73, "Key speed", 0},           /* 20 WPM */
    {0x0E, 128, "Processor level", 0},
    {0x12, 128, "NB level", 0},
    {0x15, 128, "Monitor level", 0},
    {0x16, 128, "VOX gain", 0},
};

/* 0 to 255 each, as RM and SM0 answer. */
static const civ_item_t ft991a_meters[] = {
    {0x01, 0, "Busy", 0},
    {0x02, 12, "S-meter", 0}, /* S1 [H, FT991_STR_CAL] */
    {0x11, 0, "Power output", 0},
    {0x12, 0, "SWR", 0},
    {0x13, 0, "ALC", 0},
    {0x14, 0, "COMP", 0},
    {0x15, 192, "VDD", 0}, /* 13.8 V [H, FT991_VD_CAL] */
    {0x16, 0, "ID", 0},
};

static const civ_item_t ft991a_funcs[] = {
    {0x02, 0, "Preamp", "IPO|AMP 1|AMP 2"},
    {0x12, 4, "AGC", "off|fast|mid|slow|auto"},
    {0x22, 0, "Noise blanker", 0},
    {0x40, 0, "Noise reduction", 0},
    {0x41, 0, "Auto notch", 0},
    {0x44, 0, "Speech processor", 0},
    {0x45, 0, "Monitor", 0},
    {0x46, 0, "VOX", 0},
    {0x47, 0, "Break-in", 0},
    {0x48, 0, "Manual notch", 0},
    {0x50, 0, "Dial lock", 0},
    {0x5D, 0, "Tone", "off|CTCSS enc/dec|CTCSS enc|DCS enc/dec|DCS enc"},
    {0x70, 0, "Contour", 0},
    {0x71, 0, "APF", 0},
    {0x72, 0, "Keyer", 0},
    {0x73, 0, "Parametric mic EQ", 0},
};

/* MD0's codes and SH0's highest width [M]. AM, FM and C4FM are not in the
 * table of widths. Data modes start at 3000 Hz (17): ready for digital modes.
 * RTTY and DATA share the columns "RTTY/PSK". */
static const yaesu_mode_t ft991a_mode_table[] = {
    {'1', 0x00, false, 0, 21, 0},          /* LSB */
    {'2', 0x01, false, 0, 21, 0},          /* USB */
    {'3', 0x03, false, 0, 17, 0},          /* CW-U */
    {'4', 0x05, false, 1, 0, 0},           /* FM */
    {'5', 0x02, false, 1, 0, 0},           /* AM */
    {'6', 0x04, false, 0, 17, 0},          /* RTTY-LSB */
    {'7', 0x07, false, 0, 17, 0},          /* CW-L */
    {'8', 0x00, true, 0, 17, 17},          /* DATA-LSB */
    {'9', 0x08, false, 0, 17, 0},          /* RTTY-USB */
    {'A', 0x05, true, 1, 0, 0},            /* DATA-FM */
    {'B', 0x05, false, 2, 0, 0},           /* FM-N */
    {'C', 0x01, true, 0, 17, 17},          /* DATA-USB */
    {'D', 0x02, false, 2, 0, 0},           /* AM-N */
    {'E', CIV_MODE_C4FM, false, 1, 0, 0},  /* C4FM */
};

/* A level or a function: how CAT carries an entry of the tables above. */
#define LEVEL(cmd_, digits_, lo_, hi_, sub_) \
    {.cmd = cmd_, .digits = digits_, .store = YAESU_LEVEL, .sub = sub_, .lo = lo_, .hi = hi_}
#define FUNC(cmd_, digits_, lo_, hi_, sub_) \
    {.cmd = cmd_, .digits = digits_, .store = YAESU_FUNC, .sub = sub_, .lo = lo_, .hi = hi_}
/* A number kept by itself. */
#define REG(cmd_, digits_, lo_, hi_, initial_) \
    {.cmd = cmd_, .digits = digits_, .store = YAESU_REG, .lo = lo_, .hi = hi_, .initial = initial_}

static const yaesu_item_t ft991a_items[] = {
    LEVEL("AG0", 3, 0, 255, 0x01),
    LEVEL("RG0", 3, 0, 255, 0x02),
    LEVEL("SQ0", 3, 0, 100, 0x03),
    LEVEL("RL0", 2, 1, 15, 0x06),
    LEVEL("KP", 2, 0, 75, 0x09),  /* 300 to 1050 Hz */
    LEVEL("PC", 3, 5, 100, 0x0A), /* W */
    LEVEL("MG", 3, 0, 100, 0x0B),
    LEVEL("KS", 3, 4, 60, 0x0C), /* WPM */
    LEVEL("PL", 3, 0, 100, 0x0E),
    LEVEL("NL0", 3, 0, 10, 0x12),
    LEVEL("ML1", 3, 0, 100, 0x15),
    LEVEL("VG", 3, 0, 100, 0x16),

    FUNC("PA0", 1, 0, 2, 0x02),
    FUNC("GT0", 1, 0, 4, 0x12), /* auto reads back as 4 (auto-fast); the radio also answers 5 and 6 */
    FUNC("NB0", 1, 0, 1, 0x22),
    FUNC("NR0", 1, 0, 1, 0x40),
    FUNC("BC0", 1, 0, 1, 0x41),
    FUNC("PR0", 1, 0, 1, 0x44), /* [M] has 1 off, 2 on; radios were found to use 0 and 1 [H] */
    FUNC("ML0", 3, 0, 1, 0x45),
    FUNC("VX", 1, 0, 1, 0x46),
    FUNC("BI", 1, 0, 1, 0x47),
    FUNC("BP00", 3, 0, 1, 0x48),
    FUNC("LK", 1, 0, 1, 0x50),
    FUNC("CT0", 1, 0, 4, 0x5D),
    FUNC("CO00", 4, 0, 1, 0x70),
    FUNC("CO02", 4, 0, 1, 0x71),
    FUNC("KR", 1, 0, 1, 0x72),
    FUNC("PR1", 1, 0, 1, 0x73), /* taken to be the same as PR0: [H] does not use it */

    REG("AI", 1, 0, 1, 0),
    REG("BP01", 3, 1, 320, 100),  /* notch, tens of Hz */
    REG("CN00", 3, 0, 49, 12),    /* CTCSS, 100.0 Hz */
    REG("CN01", 3, 0, 103, 0),    /* DCS, 023 */
    REG("CO01", 4, 10, 3200, 1500), /* contour, Hz */
    REG("CO03", 4, 0, 50, 25),    /* APF, 0 Hz */
    REG("CS", 1, 0, 1, 0),
    REG("FS", 1, 0, 1, 0),
    {.cmd = "IS0", .digits = 4, .is_signed = true, .store = YAESU_REG, .lo = -1200, .hi = 1200, .step = 20},
    REG("MS", 1, 0, 5, 2), /* PO */
    REG("SC", 1, 0, 2, 0),
    REG("SD", 4, 30, 3000, 200), /* ms */
    REG("TS", 1, 0, 1, 0),
    {.cmd = "VD", .digits = 4, .store = YAESU_REG, .lo = 30, .hi = 3000, .step = 10, .initial = 500}, /* ms */

    /* The menu: what sets CAT, audio and PTT up, and what [H] sends. */
    REG("EX031", 1, 0, 3, 3), /* CAT RATE 38400 bps, as [S]; USB has no speed */
    REG("EX032", 1, 0, 3, 0), /* CAT TOT 10 ms. [H] sets 1 when it opens the radio */
    REG("EX033", 1, 0, 1, 1), /* CAT RTS */
    REG("EX060", 1, 0, 3, 0), /* PC KEYING off */
    REG("EX062", 1, 0, 1, 1), /* DATA MODE: OTHER. PSK by default, OTHER for sound-card modes [S] */
    {.cmd = "EX064", .digits = 4, .is_signed = true, .store = YAESU_REG, .lo = -3000, .hi = 3000, .step = 10}, /* 0 [S] */
    {.cmd = "EX065", .digits = 4, .is_signed = true, .store = YAESU_REG, .lo = -3000, .hi = 3000, .step = 10}, /* 0 [S] */
    REG("EX070", 1, 0, 1, 1), /* DATA IN SELECT: REAR, the default [S] */
    REG("EX071", 1, 0, 2, 0), /* DATA PTT SELECT: DAKY, the default [S] */
    REG("EX072", 1, 1, 2, 2), /* DATA PORT SELECT: USB. DATA by default, USB for a computer [S] */
    REG("EX073", 3, 0, 100, 50), /* DATA OUT LEVEL, the default [S] */
    {.cmd = "EX080", .digits = 4, .store = YAESU_REG, .lo = 0, .hi = 1000, .step = 10, .initial = 100},   /* shift, kHz: 28 MHz */
    {.cmd = "EX081", .digits = 4, .store = YAESU_REG, .lo = 0, .hi = 4000, .step = 10, .initial = 1000},  /* 50 MHz */
    {.cmd = "EX082", .digits = 4, .store = YAESU_REG, .lo = 0, .hi = 4000, .step = 10, .initial = 600},   /* 144 MHz */
    {.cmd = "EX083", .digits = 5, .store = YAESU_REG, .lo = 0, .hi = 10000, .step = 10, .initial = 5000}, /* 430 MHz */
    REG("EX106", 1, 0, 1, 0),    /* SSB MIC SELECT: MIC, the default [S] */
    REG("EX107", 3, 0, 100, 50), /* SSB OUT LEVEL */
    REG("EX108", 1, 0, 2, 0),    /* SSB PTT SELECT: DAKY */
    REG("EX109", 1, 0, 1, 1),    /* SSB PORT SELECT: USB */
    REG("EX137", 3, 5, 100, 100), /* TX MAX POWER, W: HF */
    REG("EX138", 3, 5, 100, 100), /* 50 MHz */
    REG("EX139", 3, 5, 50, 50),   /* 144 MHz */
    REG("EX140", 3, 5, 50, 50),   /* 430 MHz */
    REG("EX142", 1, 0, 1, 0),     /* VOX SELECT: MIC */
    REG("EX145", 3, 0, 100, 50),  /* ANTI VOX GAIN */
    REG("EX147", 4, 30, 3000, 500), /* DATA VOX DELAY, ms. [H] reads it as the anti-VOX level, which it sets at EX145 */
};

static const yaesu_tables_t ft991a_tables = {
    .id = "0670",
    .modes = ft991a_mode_table,
    .n_modes = ARRAY_LEN(ft991a_mode_table),
    .items = ft991a_items,
    .n_items = ARRAY_LEN(ft991a_items),
    /* BS's bands are [M], the frequency in each [-]. */
    .band_hz = {1840000, 3573000, 5357000, 7074000, 10136000, 14074000, 18100000, 21074000, 24915000, 28074000,
                50313000, 15000000 /* GEN */, 1000000 /* MW */, 0 /* none */, 120000000 /* AIR */, 144174000,
                432174000},
};

_Static_assert(ARRAY_LEN(ft991a_items) <= YAESU_MAX_ITEMS, "every item needs a register");
_Static_assert(ARRAY_LEN(ft991a_mode_table) <= YAESU_MAX_MODES, "every mode needs a register");

const civ_rig_t rig_ft991a = {
    .name = "Yaesu FT-991A",
    .hamlib_model = 1035,
    .default_addr = 0x00, /* none: it has no CI-V */

    .id = 0,
    .id_len = 0,

    .modes = ft991a_modes,
    .n_modes = sizeof ft991a_modes,
    .max_filter = 2, /* 1 wide, 2 narrow */

    .rx = ft991a_rx,
    .n_rx = ARRAY_LEN(ft991a_rx),
    .tx = ft991a_tx,
    .n_tx = ARRAY_LEN(ft991a_tx),

    .levels = ft991a_levels,
    .n_levels = ARRAY_LEN(ft991a_levels),
    .meters = ft991a_meters,
    .n_meters = ARRAY_LEN(ft991a_meters),
    .funcs = ft991a_funcs,
    .n_funcs = ARRAY_LEN(ft991a_funcs),

    /* What the front panel shows. None of it is CI-V on the wire. */
    .caps = CIV_CAP_DATA_MODE | CIV_CAP_VFO_EQUAL | CIV_CAP_DUPLEX | CIV_CAP_POWER | CIV_CAP_TUNER | CIV_CAP_RIT |
            CIV_CAP_FILTER_BW | CIV_CAP_ATT,
    .att_on = 0x01,

    .init_freq = {14074000, 7074000},
    .init_mode = 0x01, /* with data: DATA-USB, ready for digital modes */
    .init_filter = 1,
    .init_data = true,

    .extra = yaesu_panel,
    .text = yaesu_text,
    .text_end = ';',
    .text_tables = &ft991a_tables,
    .power_up = yaesu_power_up,
};
