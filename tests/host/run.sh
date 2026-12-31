#!/bin/sh
# Builds and runs the tests that need no board, in parallel. Usage: tests/host/run.sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cxx="${CXX:-c++} -std=c++20 -Wall -Wextra -g"
memory="-fsanitize=address,undefined"

wav_file() {
    $cxx $memory -Icomponents/wav_file/include tests/host/wav_file_test.cpp \
        components/wav_file/wav_file.cpp -o "$out/wav_file_test"
    "$out/wav_file_test" "$out"
}

# Built twice: once for memory errors, once for data races between capture and writer.
meeting() {
    $cxx "$2" -Icomponents/meeting_service/include -Icomponents/epaper_ui/include \
        tests/host/meeting_test.cpp -o "$out/meeting_test_$1"
    "$out/meeting_test_$1"
}

# The real meeting, archive and transcription code; see the test for what is simulated. cJSON
# comes from ESP-IDF, so this part is skipped when IDF_PATH is not set.
pipeline() {
    if [ -z "${IDF_PATH:-}" ]; then
        echo "recording pipeline: SKIPPED (run ESP-IDF's export.sh first)"
        return 0
    fi
    json="$IDF_PATH/components/json/cJSON"
    ${CC:-cc} -g -c "$json/cJSON.c" -o "$out/cjson.o"
    c=components
    $cxx -Wno-missing-field-initializers -Wno-unused-const-variable $memory -Itests/host/stubs -I"$json" \
        -I$c/wav_file/include -I$c/recording_archive_service/include -I$c/recording_service/include \
        -I$c/storage_service/include -I$c/transcription_service/include -I$c/gemini_service/include \
        -I$c/background_worker/include -I$c/meeting_service/include -I$c/task_config/include \
        tests/host/recording_pipeline_test.cpp $c/wav_file/wav_file.cpp \
        $c/recording_archive_service/recording_archive_service.cpp \
        $c/transcription_service/transcription_service.cpp $c/meeting_service/meeting_service.cpp \
        "$out/cjson.o" -o "$out/pipeline"
    "$out/pipeline" normal "$out/card_normal" &
    normal=$!
    "$out/pipeline" crash "$out/card" && "$out/pipeline" recover "$out/card" &&
        "$out/pipeline" resume "$out/card"
    crashed=$?
    wait $normal && [ $crashed -eq 0 ]
}

pids=""
wav_file & pids="$pids $!"
pipeline & pids="$pids $!"
meeting memory "$memory" & pids="$pids $!"
meeting threads -fsanitize=thread & pids="$pids $!"
status=0
for pid in $pids; do
    wait "$pid" || status=1
done
exit $status
