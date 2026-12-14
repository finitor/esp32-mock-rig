#!/bin/sh
# Acceptance check: real Hamlib (rigctl) against the CAT parser over a pty.
# Needs no radio and no ESP32, only rigctl on PATH.
#
#   ./rigctl_check.sh            IC-705, Hamlib model 3085
#   MODEL=3088 ./rigctl_check.sh the G90 personality, Hamlib model 3088
#   MODEL=1035 ./rigctl_check.sh the FT-991A personality, Hamlib model 1035
#   MODEL=3073 ./rigctl_check.sh try another Hamlib model against the IC-705 personality
#
# Expected values were recorded with Hamlib 4.7.1, the FT-991A's with 4.7.2. A different Hamlib version
# may format a value differently; the "rejected commands" check at the end
# does not depend on formatting.
set -eu
cd "$(dirname "$0")"

MODEL=${MODEL:-3085}
LINK="$PWD/build/civ"
LOG="build/rigctl_pty.log"

command -v rigctl >/dev/null || { echo "rigctl not found: install Hamlib"; exit 2; }
make -s build/civ_pty

# The parser takes the personality the model names, if there is one.
RIG=3085
case "$MODEL" in 3088 | 1035) RIG=$MODEL ;; esac
./build/civ_pty -m "$RIG" "$LINK" 2>"$LOG" &
PID=$!
trap 'kill $PID 2>/dev/null || true' EXIT
i=0
while [ ! -e "$LINK" ] && [ $i -lt 50 ]; do
    sleep 0.1
    i=$((i + 1))
done

fail=0
check() {
    want=$1
    shift
    got=$(rigctl -m "$MODEL" -r "$LINK" "$@" 2>/dev/null | tr '\n' ' ' | sed 's/ *$//')
    if [ "$got" = "$want" ]; then
        echo "ok    $*"
    else
        echo "FAIL  $*"
        echo "      want: $want"
        echo "      got:  $got"
        fail=1
    fi
}

echo "rigctl -m $MODEL ($(rigctl --version 2>/dev/null | cut -d' ' -f1-3))"
if [ "$RIG" = 3088 ]; then
    # Hamlib's G90 backend has no width for the data modes and reports the
    # split VFO as None.
    check "14074000 PKTUSB 0 0 None 0"        f m s t
    check "7074000"                           F 7074000 f
    check "PKTUSB 0"                          M PKTUSB 0 m
    check "PKTLSB 0"                          M PKTLSB 0 m
    check "LSB 2400"                          M LSB 2400 m
    check "USB 3000"                          M USB 3000 m
    check "CW 500"                            M CW 500 m
    check "CWR 500"                           M CWR 500 m
    check "FM 10000"                          M FM 10000 m
    check "1"                                 T 1 t
    check "0"                                 T 0 t
    check "1 VFOB"                            S 1 VFOB s
    check "7075000"                           I 7075000 i
    check "PKTUSB 0"                          X PKTUSB 0 x
    check "0 VFOA"                            S 0 VFOA s
    check "7075000"                           V VFOB f
    check "7074000"                           V VFOA f
    check "0.498039"                          L RFPOWER 0.5 l RFPOWER
    check "0.298039"                          L AF 0.3 l AF
    check "0.2"                               L SQL 0.2 l SQL
    check "700"                               L CWPITCH 700 l CWPITCH
    check "-27"                               l STRENGTH
    check "1"                                 l SWR
    check "1"                                 l MICGAIN
    check "2"                                 L AGC 2 l AGC
    check "10"                                L PREAMP 10 l PREAMP
    check "12"                                L ATT 12 l ATT
    check "1"                                 U NB 1 u NB
    check "1"                                 U COMP 1 u COMP
    check "1"                                 U LOCK 1 u LOCK
    check ""                                  G TUNE
    check ""                                  G XCHG
elif [ "$RIG" = 1035 ]; then
    # Not checked, because Hamlib 4.7.2's FT-991 backend cannot do them with
    # any radio: RIT and XIT offsets, and reading the mode in C4FM.
    check "14074000 PKTUSB 3000 0 VFOA 0"    f m s t
    check "7074000"                          F 7074000 f
    check "PKTUSB 0"                         M PKTUSB 0 m
    check "PKTLSB 3000"                      M PKTLSB 3000 m
    check "LSB 2400"                         M LSB 2400 m
    check "USB 3000"                         M USB 3000 m
    check "CW 500"                           M CW 500 m
    check "CWR 500"                          M CWR 500 m
    check "RTTY 500"                         M RTTY 500 m
    check "AM 9000"                          M AM 9000 m
    check "AMN 6000"                         M AMN 6000 m
    check "FM 16000"                         M FM 16000 m
    check "FMN 9000"                         M FMN 9000 m
    check "FM-D 16000"                       M PKTFM 16000 m
    check ""                                 M C4FM 16000
    check "PKTUSB 0"                         M PKTUSB 0 m
    check "1"                                T 1 t
    check "0"                                T 0 t
    check "1 VFOB"                           S 1 VFOB s
    check "7075000"                          I 7075000 i
    check "PKTUSB 500"                       X PKTUSB 0 x
    check "14074000"                         F 14074000 f
    check "0 VFOA"                           S 0 VFOA s
    check "7075000"                          V VFOB f
    check "14074000"                         V VFOA f
    check "0.5"                              L RFPOWER 0.5 l RFPOWER
    check "0.301961"                         L AF 0.3 l AF
    check "0.498039"                         L RF 0.5 l RF
    check "0.2"                              L SQL 0.2 l SQL
    check "0.4"                              L MICGAIN 0.4 l MICGAIN
    check "25"                               L KEYSPD 25 l KEYSPD
    check "700"                              L CWPITCH 700 l CWPITCH
    check "0.5"                              L COMP 0.5 l COMP
    check "0.466667"                         L NR 0.5 l NR
    check "5"                                L NB 5 l NB
    check "0.6"                              L VOXGAIN 0.6 l VOXGAIN
    check "1500"                             L NOTCHF 1500 l NOTCHF
    check "2"                                L AGC 2 l AGC
    check "10"                               L PREAMP 10 l PREAMP
    check "12"                               L ATT 12 l ATT
    check "-48"                              l STRENGTH
    check "1"                                l SWR
    check "13.8"                             l VD_METER
    check "1"                                U NB 1 u NB
    check "1"                                U COMP 1 u COMP
    check "1"                                U LOCK 1 u LOCK
    check "1"                                U VOX 1 u VOX
    check "1"                                U TUNER 1 u TUNER
    check "145500000"                        F 145500000 f
    check "FM 16000"                         M FM 16000 m
    check "+"                                R + r
    check "600000"                           O 600000 o
    check "1000"                             C 1000 c
    check ""                                 G XCHG
    check ""                                 G CPY
    check "1"                                get_powerstat
else
    check "14074000 PKTUSB 3000 0 currVFO 0" f m s t
    check "7074000"                           F 7074000 f
    check "PKTUSB 3000"                       M PKTUSB 0 m
    check "LSB 3000"                          M LSB 0 m
    check "CW 500"                            M CW 500 m
    check "1"                                 T 1 t
    check "0"                                 T 0 t
    check "1 VFOB"                            S 1 VFOB s
    check "7075000"                           I 7075000 i
    check "0 VFOA"                            S 0 VFOA s
    check "7075000"                           V VFOB f
    check "7074000"                           V VFOA f
    check "0.498039"                          L RFPOWER 0.5 l RFPOWER
    check "-47"                               l STRENGTH
    check "1"                                 U NB 1 u NB
    check "1"                                 get_powerstat
fi

frames=$(grep -c '^<-' "$LOG" || true)
NG='fa fd$'
[ "$RIG" = 1035 ] && NG='-> ?;'
ng=$(grep -c -e "$NG" "$LOG" || true)
echo "$frames frames received, $ng rejected"
if [ "$ng" -ne 0 ]; then
    echo "Commands the parser rejected:"
    grep -B1 -e "$NG" "$LOG" | grep '^<-' | sort | uniq -c
    fail=1
fi
[ "$fail" -eq 0 ] && echo "PASS" || echo "FAILED"
exit "$fail"
