# Adding a radio

The mock imitates a radio through a personality: one module of constant tables that says what makes that radio different over CAT. This file is the procedure for adding one. Why the parts are shaped as they are is in [DESIGN.md](DESIGN.md), under [CAT emulation](DESIGN.md#cat-emulation).

A new radio is a new module, a line in a few lists, tests, and a section in the design. The CI-V core, the mock's own controls, the web console and its page are not changed.

## Before starting

- **The radio must speak Icom CI-V or Yaesu's ASCII commands.** For CI-V follow the steps as they stand. For a Yaesu with commands like `FA014250000;` also read [A Yaesu radio](#a-yaesu-radio). Another protocol (Kenwood's, Elecraft's, an older Yaesu's five-byte commands) needs a module of its own beside `cat_yaesu` first, which is a design change.
- **It needs a Hamlib model number of its own.** The number is how the radio is chosen everywhere: the mock's control `60`, the choice kept in flash, `/api/rig` in the web console. No two personalities may share one, and it must be at most 9999, because `60` carries it as four BCD digits.
- **Every fact needs a source.** The maker's CI-V table, Hamlib's backend for the radio, or a logged session with the radio or with Hamlib. Mark each reply in the module with where it comes from, as [rig_g90.c](components/rig_g90/rig_g90.c) does, and leave out what has no source: a function stays a plain switch and a meter a raw number sooner than being named from memory.

## 1. See what Hamlib sends

Before writing anything, run Hamlib's backend for the radio against the IC-705 personality on the host. The script's value checks are the IC-705's and may fail; what matters is the list of commands the parser rejected, printed at the end:

```bash
MODEL=<model> host/rigctl_check.sh
```

For a session by hand, start the parser behind a pseudo-terminal in one shell (it logs every frame in hex) and point `rigctl` at it from another:

```bash
make -C host build/civ_pty
```

```bash
host/build/civ_pty host/build/civ
```

```bash
rigctl -m <model> -r host/build/civ -vvvv
```

What Hamlib sends, and what it accepts back, is the first source for the personality and later becomes its test fixtures.

## 2. Write the personality

Create `components/rig_<name>/` with three files, after the G90's:

| File | Contents |
| --- | --- |
| `rig_<name>.c` | One `const civ_rig_t rig_<name>`, its tables, and a comment at the top listing the sources and the known differences from the real radio |
| `include/rig_<name>.h` | The `extern` declaration |
| `CMakeLists.txt` | `idf_component_register` with `REQUIRES cat_civ` |

The module is portable C: no ESP-IDF headers, so that the host build compiles it too.

`civ_rig_t` is defined in [cat_civ.h](components/cat_civ/include/cat_civ.h). It holds:

| Field | Meaning |
| --- | --- |
| `name`, `hamlib_model`, `default_addr` | The name shown in the console, the model number, and the radio's own CI-V address. The mock answers at any address; the core uses `default_addr` only as the address of the commands the front panel runs. |
| `id`, `id_len` | The data bytes of the `19 00` reply |
| `modes`, `n_modes`, `max_filter` | The mode bytes the radio accepts, and how many filters it has |
| `rx`, `tx` | The frequencies it accepts, and the bands it will transmit on |
| `levels`, `meters`, `funcs` | The `14`, `15` and `16` sub-commands it has, each with its power-up value, its name on the front panel, and for a function the names of its values where there is a source for them |
| `settings` | The `1A 05` menu items it has; any other item answers `FA`. Add an item when a client is seen to send it. |
| `caps` | Which optional commands exist (`CIV_CAP_X25_X26`, `CIV_CAP_DATA_MODE`, `CIV_CAP_RIT` and the rest). A command without its capability answers `FA`. |
| `att_on` | The byte `11` carries for the attenuator switched in, or 0 for the panel to show the byte and not set it |
| `init_freq`, `init_mode`, `init_filter`, `init_data`, `init_filter_bw` | The state at power-up |
| `extra` | A handler tried before the core, or NULL |

The core's state has room for 32 levels, 32 functions, 16 meters and 8 menu settings (`CIV_MAX_LEVELS` and the rest).

**The `extra` handler** is for commands only this radio has, or answers in its own way. It returns `CIV_PASS` to leave a command to the core, or sends the reply itself with `civ_reply()`, `civ_reply_ok()` or `civ_reply_ng()` and returns `CIV_DONE`. The BCD helpers at the end of `cat_civ.h` are for it. Keep it small: whatever the tables can say belongs in the tables, because the front panel is built from them.

Do not change `cat_civ` to suit the radio, and do not name the radio there. If the core lacks a command that several radios share, add it to the core behind a capability bit; if only this radio has it, it goes in `extra`.

### A Yaesu radio

The module is tables here too, after [rig_ft991a.c](components/rig_ft991a/rig_ft991a.c), with `REQUIRES cat_civ cat_yaesu`:

- Point `text` at `yaesu_text`, `extra` at `yaesu_panel`, `power_up` at `yaesu_power_up`, set `text_end` to `';'`, and point `text_tables` at a `yaesu_tables_t` ([cat_yaesu.h](components/cat_yaesu/include/cat_yaesu.h)): the `ID;` answer, the modes of `MD0`, the frequency each `BS` band goes to, and the items.
- An item is a command that holds one number: the letters and fixed digits before the value, how many digits, the range and the step. As a level or a function it is tied by a number to an entry of `levels` or `funcs`, which is what the front panel shows; those numbers are the mock's own. There is room for 77 items.
- The commands `cat_yaesu` answers in code are listed at the top of its header, and were written for the FT-991A. Check each against the new radio's manual: digits and answers differ between Yaesu's radios (`IF`, `SH`, `FT` and `RM` among them). What differs belongs in `yaesu_tables_t`, not in a test for the radio's name.
- In step 1, run Hamlib against the FT-991A's personality instead: `host/build/civ_pty -m 1035 host/build/civ`.

## 3. Register it

| Where | Change |
| --- | --- |
| [main/main.c](main/main.c) | Include the header, add `&rig_<name>` to `s_rigs[]`, and add a branch for the new Kconfig choice in `rig_at_start()` |
| [main/Kconfig.projbuild](main/Kconfig.projbuild) | A `MOCK_RIG_<NAME>` entry in the `MOCK_RIG` choice |
| [main/CMakeLists.txt](main/CMakeLists.txt) | `rig_<name>` in `PRIV_REQUIRES` |
| [host/Makefile](host/Makefile) | The include path in `CPPFLAGS`, the source in `CORE`, the header in `HDRS` |
| [host/civ_pty.c](host/civ_pty.c) | Include the header, add it to `rigs[]`, and add the model to the `-m` option |
| [host/console_sim.c](host/console_sim.c) | Include the header and add it to `rigs[]` |
| [host/tools/mockctl.py](host/tools/mockctl.py) | A name in `RIGS`, a line for it in `REFUSALS`, and the name in the usage text at the top |

The Kconfig choice is only the radio a board starts as before it has been told; a board that has been told keeps its radio in flash.

## 4. Test it

- **[host/test_civ.c](host/test_civ.c):** add tests for the radio, as `test_g90_rigctl` and `test_g90_manual` are for the G90: the frames Hamlib was logged sending with the replies it accepted, then the rest of the radio's command table, then what the radio must refuse. Add the radio to the list in `test_panel_names` and raise its loop's count.
- **[host/rigctl_check.sh](host/rigctl_check.sh):** have the new model choose its own personality (the `RIG=` lines), and add a block of `check` lines with what `rigctl` prints for this radio. Add a `MODEL=<model> ./rigctl_check.sh` line to the `rigctl` target in the Makefile.
- **[host/mockctl_check.sh](host/mockctl_check.sh):** the check for a wrong name expects the text "rig is ic705 or g90 or ft991a", which lists every name in `RIGS` and so changes. Add a check that `rig=<name>` is taken.
- **[host/tools/console_sim.py](host/tools/console_sim.py):** its check expects three radios in `/api/info` (`len(info["rigs"]) == 3`); raise the count.

`host/test_ctl.c` and `host/test_console.c` hold lists of their own and need no change.

Then run all four host checks and build the firmware. The second needs Hamlib's `rigctl` on the path and must end with no command rejected:

```bash
make -C host test
```

```bash
make -C host rigctl
```

```bash
make -C host mockctl
```

```bash
make -C host console
```

```bash
idf.py build
```

To see the radio's front panel in a browser while Hamlib drives it, start the simulator, choose the radio in the page's header at `http://localhost:8080`, and point `rigctl` at `host/build/cat-a`:

```bash
make -C host radio-sim
```

## 5. Write it down

- **[DESIGN.md](DESIGN.md):** a row in the table of personalities; a section for the radio like [G90 personality](DESIGN.md#g90-personality), with its sources, its command table with a source for each row, and its known differences from the real radio; the module in the repository layout; a dated line in the decision log; the Status section; and open questions for whatever could not be checked.
- **[README.md](README.md) and [AGENTS.md](AGENTS.md):** wherever they list the radios, their Hamlib models and the `rig=` names.
- **[mock_ctl.h](components/mock_ctl/include/mock_ctl.h):** the comment on control `60`, which lists the model numbers.

## 6. Try it on a board

Passing Hamlib on the host shows that Hamlib accepts the replies, not that a board gives them. Flash a board, make it the new radio, and run the CAT acceptance test against it (`f`, `F 7074000`, `m`, `T 1`, `T 0`, with no Hamlib errors):

```bash
python3 host/tools/mockctl.py -p <CAT port> rig=<name>
```

```bash
rigctl -m <model> -r <CAT port> -vvvv
```

Neither shows that the personality matches the real radio. Until it has been compared with one, say so in the design, as the G90's section does.

## What needs no change

- **Choosing the radio at run time.** Control `60`, `mockctl.py rig=`, the console's selector and the copy kept in flash all work from the list given to `mock_ctl_set_rigs()`.
- **The front panel.** The page builds it from `/api/radio`, which `console_api` builds from the personality's tables. Neither may name a radio.
- **USB.** The device is the same sound card and serial port whichever radio it imitates, so the descriptors and the endpoint budget are untouched.
- **Audio, the channel, the link and the mock's own controls.** None of them knows which radio is imitated.

If a new radio seems to need a change in one of these, that is a design change: read the section of [DESIGN.md](DESIGN.md) it belongs to first.
