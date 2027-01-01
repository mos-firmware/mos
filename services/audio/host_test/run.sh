#!/bin/sh
# Host test for services/audio: AT reply parser + MP3 streaming/seeking.
# Needs only a C compiler and libm; minimp3 is vendored in the component.
set -eu
cd "$(dirname "$0")"

CC=${CC:-gcc}
OUT=.build/mos_audio_host_test
mkdir -p .build

# The fixtures are generated 1 kHz tones (see README): a 3 s 16 kHz mono file
# and a 2 s 44.1 kHz stereo file, so both the bypass and the resampler paths are
# exercised. They are small enough to keep in the tree.
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror \
    -DMINIMP3_ONLY_MP3 -DMINIMP3_NO_SIMD -DMINIMP3_NO_STDIO \
    -I.. -I../third_party/minimp3 -I../../../os/interfaces \
    test_audio.c \
    ../mos_audio_at_parse.c \
    ../mos_audio_mp3.c \
    ../third_party/minimp3/minimp3.c \
    -lm -o "$OUT"

"./$OUT"

# Service-owned session policy model (P1-03): seeded 48 checks, sanitized.
MODEL_OUT=.build/mos_audio_session_model_test
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I.. \
    test_session_model.c ../mos_audio_session_model.c \
    -o "$MODEL_OUT"
"./$MODEL_OUT"

# Service-owned audio queue policy (P1-03c): bounds/copy/next/prev/EOF/
# remembered Music queue/index, interruption busy, VOICE single-source. Sanitized.
QUEUE_OUT=.build/mos_audio_queue_model_test
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I.. \
    test_queue_model.c ../mos_audio_session_model.c \
    -o "$QUEUE_OUT"
"./$QUEUE_OUT"

# Production backend generation/ack seam + real minimp3 open/header results.
BACKEND_OUT=.build/mos_audio_backend_test
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -DMINIMP3_ONLY_MP3 -DMINIMP3_NO_SIMD -DMINIMP3_NO_STDIO \
    -I.. -I../third_party/minimp3 -I../../../os/interfaces -I../../../sdk/include \
    test_audio_backend.c ../mos_audio_backend.c ../mos_audio_mp3.c \
    ../third_party/minimp3/minimp3.c \
    -lm -o "$BACKEND_OUT"
"./$BACKEND_OUT"

# Production canonical WAV writer + decoder (P1-04), sanitized.
WAV_OUT=.build/mos_audio_wav_test
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I.. -I../../../os/interfaces \
    test_audio_wav.c ../mos_audio_wav.c ../mos_audio_wavrec.c \
    -o "$WAV_OUT"
"./$WAV_OUT"
