#!/bin/sh
# Natural-sounding voice files for the alarm (offline neural TTS, Piper), same names as tools/mkvoice.sh:
#   tools/mkvoice_piper.sh [sk|en] [folder]      e.g. tools/mkvoice_piper.sh sk sd/ALARM
# Run it on a PC (Linux / WSL / macOS). Needs: python3, ffmpeg, and a one-time download of a voice model
# (after that everything works offline, the board only plays the finished WAV files):
#   pip install piper-tts
#   mkdir -p ~/piper && cd ~/piper
#   # Slovak:  sk_SK-lili-medium.onnx + sk_SK-lili-medium.onnx.json
#   # English: en_US-lessac-medium.onnx + en_US-lessac-medium.onnx.json
#   # (both from https://huggingface.co/rhasspy/piper-voices - folders sk/sk_SK/lili/medium, en/en_US/lessac/medium)
# Env: PIPER_DIR (models, default ~/piper), PIPER_MODEL (full path of a .onnx to use instead), RATE (default 22050),
#      LENGTH (speech speed, 1.0 = normal, 1.15 = a bit slower; default 1.1)
# Output: 22.05 kHz mono 16-bit WAV, loudness normalised, silence trimmed. The board plays 8-48 kHz.
set -e
L=${1:-sk}; D=${2:-sd/ALARM}
PIPER_DIR=${PIPER_DIR:-$HOME/piper}; RATE=${RATE:-22050}; LENGTH=${LENGTH:-1.1}
if [ "$L" = sk ]; then M=${PIPER_MODEL:-$PIPER_DIR/sk_SK-lili-medium.onnx}; else M=${PIPER_MODEL:-$PIPER_DIR/en_US-lessac-medium.onnx}; fi
[ -f "$M" ] || { echo "voice model not found: $M (see the header of this script)"; exit 1; }
if command -v piper >/dev/null 2>&1; then P="piper"; else P="python3 -m piper"; fi
mkdir -p "$D"; T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
say() {   # say NAME "text"
    printf '%s' "$2" | $P --model "$M" --length_scale "$LENGTH" --output_file "$T/x.wav" >/dev/null
    ffmpeg -loglevel error -y -i "$T/x.wav" \
        -af "silenceremove=start_periods=1:start_threshold=-50dB,areverse,silenceremove=start_periods=1:start_threshold=-50dB,areverse,loudnorm=I=-16:TP=-1.5,apad=pad_dur=0.1" \
        -ac 1 -ar "$RATE" -c:a pcm_s16le "$D/$1.WAV"
}
if [ "$L" = sk ]; then
    say ARMING   "Alarm sa zapína. Opustite priestor."
    say ARMED    "Alarm je zapnutý."
    say ENTRY    "Zadajte kód."
    say ALARM    "Poplach!"
    say DISARMED "Alarm je vypnutý."
    say WRONG    "Nesprávny kód."
    say NOARM    "Alarm sa nedá zapnúť, zóna je otvorená."
    n=1; for w in jeden dva tri štyri päť šesť sedem osem deväť desať; do say $n "$w"; n=$((n+1)); done
else
    say ARMING   "Arming. Please leave."
    say ARMED    "The alarm is on."
    say ENTRY    "Enter the code."
    say ALARM    "Alarm!"
    say DISARMED "The alarm is off."
    say WRONG    "Wrong code."
    say NOARM    "Cannot arm, a zone is open."
    n=1; for w in one two three four five six seven eight nine ten; do say $n "$w"; n=$((n+1)); done
fi
echo "voice files in $D"
