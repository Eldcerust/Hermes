#!/usr/bin/env bash
# Exercise paired status and live media with a disposable Hermes profile.
set -euo pipefail
umask 077

if [[ $# -ne 2 && $# -ne 3 && $# -ne 5 && $# -ne 7 ]]; then
    printf 'Usage: %s HERMES PAIRED_STATUS [PAIRED_MEDIA [BROWSER_PROBE WASM_BINDINGS [REPAIR_PROBE REPAIR_BINDINGS]]]\n' "$0" >&2
    exit 2
fi
host_binary=$(realpath "$1")
paired_status=$(realpath "$2")
test -x "$host_binary"
test -x "$paired_status"
paired_media=
browser_probe=
browser_bindings=
repair_probe=
repair_bindings=
if [[ $# -ge 3 ]]; then
    paired_media=$(realpath "$3")
    test -x "$paired_media"
fi
if [[ $# -ge 5 ]]; then
    browser_probe=$(realpath "$4")
    browser_bindings=$(realpath "$5")
    test -f "$browser_probe"
    test -f "$browser_bindings/webtransport_control_spike_bg.wasm"
fi

if [[ $# -eq 7 ]]; then
    repair_probe=$(realpath "$6")
    repair_bindings=$(realpath "$7")
    test -f "$repair_probe"
    test -f "$repair_bindings/webtransport_control_spike_bg.wasm"
fi

fixture=$(mktemp -d)
host_pid=
display_pid=
pulse_pid=
host_id=0a7be626-c706-4081-9a8a-70b6bc129841
http_port=48289
status_port=48443
browser_port=48444
wss_port=48445
browser_http_port=5173
browser_key=
browser_origin=
audio_sink=
app_title="Hestia media fixture"
client="$fixture/client"
state="$fixture/host"
mkdir -p "$client" "$state" "$fixture/runtime" "$fixture/data" "$fixture/cache"
export XDG_CONFIG_HOME="$state" XDG_DATA_HOME="$fixture/data"
export XDG_RUNTIME_DIR="$fixture/runtime" XDG_CACHE_HOME="$fixture/cache"

stop_host() {
    if [[ -z $host_pid ]]; then
        return
    fi
    if kill -TERM "$host_pid" 2>/dev/null; then
        for _ in {1..80}; do
            kill -0 "$host_pid" 2>/dev/null || break
            sleep 0.1
        done
        kill -KILL "$host_pid" 2>/dev/null || true
    fi
    wait "$host_pid" 2>/dev/null || true
    host_pid=
}

cleanup() {
    local status=$?
    stop_host
    if [[ -n $display_pid ]]; then
        kill "$display_pid" 2>/dev/null || true
        wait "$display_pid" 2>/dev/null || true
    fi
    if [[ -n $pulse_pid ]]; then
        kill "$pulse_pid" 2>/dev/null || true
        wait "$pulse_pid" 2>/dev/null || true
    fi
    if [[ $status -ne 0 ]]; then
        for log in "$fixture"/host-*.log "$fixture"/media-*.log "$fixture"/browser-*.log "$fixture/xvfb.log" "$fixture/pulse.log"; do
            if [[ -f $log ]]; then
                printf '%s\n' "${log##*/}" >&2
                tail -70 "$log" >&2
            fi
        done
    fi
    rm -rf -- "$fixture"
}
trap cleanup EXIT

openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=hermes-status-fixture \
    -addext subjectAltName=IP:127.0.0.1 \
    -keyout "$state/host.key" -out "$state/host.pem" > /dev/null 2>&1
# A paired client certificate is an end entity, including in the QUIC TLS check.
openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=hestia-status-fixture \
    -addext basicConstraints=critical,CA:FALSE \
    -keyout "$client/client.key" -out "$client/client.pem" > /dev/null 2>&1
jq -n --rawfile cert "$client/client.pem" --arg id "$host_id" \
    '{root:{uniqueid:$id,
        named_devices:[{name:"Hestia status fixture",uuid:"87135f4d-1023-44c7-97f9-1e5dab3ec091",cert:$cert}]}}' \
    > "$state/hermes_state.json"
jq -n --rawfile cert "$client/client.pem" --rawfile key "$client/client.key" \
    '{unique_id:"0123456789abcdef",certificate_pem:$cert,private_key_pem:$key}' \
    > "$client/identity.json"
jq -n --rawfile cert "$state/host.pem" --argjson http "$http_port" --arg id "$host_id" \
    '{hosts:[{id:$id,name:"Hermes CI",address:"127.0.0.1",
        http_port:$http,https_port:($http-5),server_cert_pem:$cert}]}' \
    > "$client/hosts.json"
if [[ ${HERMES_TEST_NATIVE_DECODE:-0} == 1 ]]; then
    # The fixture sink has no physical output and supplies the test tone.
    audio_sink=fixture
    printf '%s\n' '{"play_audio_on_host":true}' > "$client/settings.json"
fi

jq -n --arg title "$app_title" \
    '{env:{},apps:[{name:$title,"force-virtual-display":true,"virtual-display":false}]}' \
    > "$state/apps.json"

if [[ -n $paired_media ]]; then
    export PULSE_SERVER="unix:$fixture/pulse.sock"
    export PULSE_COOKIE="$fixture/pulse.cookie"
    export PULSE_CONFIG_PATH="$fixture/pulse-config"
    export PULSE_STATE_PATH="$fixture/pulse-state"
    export PULSE_RUNTIME_PATH="$fixture/pulse-runtime"
    mkdir -p "$PULSE_CONFIG_PATH"
    head -c 256 /dev/urandom > "$PULSE_COOKIE"
    cat > "$fixture/pulse.pa" <<EOF
.fail
load-module module-native-protocol-unix socket=$fixture/pulse.sock auth-cookie=$PULSE_COOKIE
load-module module-null-sink sink_name=fixture rate=48000 channels=2
set-default-sink fixture
EOF
    if [[ -n $audio_sink ]]; then
        printf '%s\n' 'load-module module-sine sink=fixture frequency=997' >> "$fixture/pulse.pa"
    fi
    pulseaudio --daemonize=no --use-pid-file=no --exit-idle-time=-1 \
        -nF "$fixture/pulse.pa" > "$fixture/pulse.log" 2>&1 &
    pulse_pid=$!
    for _ in {1..100}; do
        [[ -S $fixture/pulse.sock ]] && break
        kill -0 "$pulse_pid"
        sleep 0.1
    done
    [[ -S $fixture/pulse.sock ]]
fi

Xvfb -noreset -nolisten tcp -screen 0 1920x1080x24 -displayfd 3 \
    3>"$fixture/display" > "$fixture/xvfb.log" 2>&1 &
display_pid=$!
for _ in {1..100}; do
    [[ -s $fixture/display ]] && break
    kill -0 "$display_pid"
    sleep 0.1
done
read -r display < "$fixture/display"
[[ $display =~ ^[0-9]+$ ]]
export DISPLAY=":$display"

find_app_id() {
    curl --noproxy 127.0.0.1 --max-time 5 -fsS \
        --cacert "$state/host.pem" --cert "$client/client.pem" --key "$client/client.key" \
        "https://127.0.0.1:$((http_port - 5))/applist?uniqueid=0123456789abcdef" |
        python3 -c '
import sys
from xml.etree import ElementTree

root = ElementTree.parse(sys.stdin).getroot()
matches = [app.findtext("ID") for app in root.findall("App") if app.findtext("AppTitle") == sys.argv[1]]
if len(matches) != 1 or not matches[0] or not matches[0].isdecimal():
    raise SystemExit("Hestia media fixture app was not listed exactly once")
print(matches[0])
' "$app_title"
}

run_media() {
    local port=$1
    local app_id
    local report
    app_id=$(find_app_id)
    report=$(timeout 25s "$paired_media" "$client" "$host_id" "$app_id" 3 |
        tee "$fixture/media-$port.log")
    printf '%s\n' "$report"
    grep -Fxq 'launch_resumed=false' <<< "$report"
    grep -Fxq 'gamestream_closed_early=false' <<< "$report"
    grep -Eq '^gamestream_video_sample_units=[1-9][0-9]*$' <<< "$report"
    grep -Eq '^gamestream_opus_sample_units=[1-9][0-9]*$' <<< "$report"
    if [[ $port -eq 0 ]]; then
        grep -Fxq 'webtransport_status=no offer' <<< "$report"
        grep -Fxq 'webtransport_video_units=0' <<< "$report"
        grep -Fxq 'webtransport_opus_units=0' <<< "$report"
    else
        grep -Fxq 'webtransport_status=attached' <<< "$report"
        grep -Fxq 'webtransport_closed_early=false' <<< "$report"
        grep -Fxq 'webtransport_invalid_datagrams=0' <<< "$report"
        grep -Eq '^webtransport_video_sample_units=[1-9][0-9]*$' <<< "$report"
        grep -Eq '^webtransport_opus_sample_units=[1-9][0-9]*$' <<< "$report"
    fi
    if [[ ${HERMES_TEST_NATIVE_DECODE:-0} == 1 ]]; then
        grep -Eq '^gamestream_video_decoded_pictures=[1-9][0-9]*$' <<< "$report"
        grep -Fxq 'gamestream_video_decoder_errors=0' <<< "$report"
        grep -Fxq 'webtransport_video_decoder_errors=0' <<< "$report"
        grep -Fxq 'gamestream_opus_decode_errors=0' <<< "$report"
        grep -Fxq 'webtransport_opus_decode_errors=0' <<< "$report"
        grep -Eq '^gamestream_opus_nonquiet_packets=[1-9][0-9]*$' <<< "$report"
        if [[ $port -eq 0 ]]; then
            grep -Fxq 'webtransport_video_decoded_pictures=0' <<< "$report"
            grep -Fxq 'webtransport_opus_decoded_packets=0' <<< "$report"
        else
            grep -Eq '^webtransport_video_decoded_pictures=[1-9][0-9]*$' <<< "$report"
            grep -Eq '^webtransport_opus_nonquiet_packets=[1-9][0-9]*$' <<< "$report"
        fi
    fi
}

run_interrupted_media() {
    local app_id
    local report
    app_id=$(find_app_id)
    report=$(timeout 25s "$paired_media" "$client" "$host_id" "$app_id" 6 \
        --failover --interrupt-webtransport-ms 1200 | tee "$fixture/media-interrupted.log")
    printf '%s\n' "$report"
    grep -Fxq 'launch_resumed=false' <<< "$report"
    grep -Fxq 'webtransport_status=attached' <<< "$report"
    grep -Fxq 'gamestream_closed_early=false' <<< "$report"
    grep -Fxq 'playback_video_decoder_errors=0' <<< "$report"
    grep -Fxq 'playback_opus_decode_errors=0' <<< "$report"
    grep -Eq '^playback_video_switch_gap_ms=[0-9]+[.][0-9]+$' <<< "$report"
    grep -Eq '^playback_opus_switch_gap_ms=[0-9]+[.][0-9]+$' <<< "$report"
    # Counts beyond the WebTransport inputs prove decoder output after the switch.
    awk -F= '
        { metric[$1] = $2 }
        END {
            if (metric["interruption_dropped_host_packets"] + 0 > 0 &&
                metric["interruption_forwarded_after"] + 0 > 0 &&
                metric["playback_gamestream_video_units"] ~ /^[1-9][0-9]*$/ &&
                metric["playback_gamestream_opus_units"] ~ /^[1-9][0-9]*$/ &&
                metric["playback_webtransport_video_units"] + 0 > 0 &&
                metric["playback_webtransport_opus_units"] + 0 > 0 &&
                metric["playback_video_decoded_pictures"] + 0 > metric["playback_webtransport_video_units"] + 0 &&
                metric["playback_opus_nonquiet_packets"] + 0 > metric["playback_webtransport_opus_units"] + 0)
                exit 0
            print "Expected a UDP interruption and H.264 and nonquiet Opus decode after the switch" > "/dev/stderr"
            exit 1
        }
    ' <<< "$report"
}


check_rebound_media() {
    local report=$1
    grep -Fxq 'launch_resumed=false' <<< "$report" || return 1
    grep -Fxq 'webtransport_status=attached' <<< "$report" || return 1
    grep -Fxq 'webtransport_closed_early=false' <<< "$report" || return 1
    grep -Fxq 'gamestream_closed_early=false' <<< "$report" || return 1
    grep -Fxq 'playback_video_decoder_errors=0' <<< "$report" || return 1
    grep -Fxq 'playback_opus_decode_errors=0' <<< "$report" || return 1
    awk -F= '
        { metric[$1] = $2 }
        END {
            previous_port = metric["rebind_previous_peer_port"] + 0
            new_port = metric["rebind_new_peer_port"] + 0
            previous_video = metric["rebind_previous_video_units"] + 0
            previous_opus = metric["rebind_previous_opus_units"] + 0
            if (previous_port > 0 && new_port > 0 && previous_port != new_port &&
                metric["rebind_new_path_host_packets"] + 0 > 0 &&
                previous_video > 0 && previous_opus > 0 &&
                metric["rebind_new_path_video_units"] + 0 > 0 &&
                metric["rebind_new_path_opus_units"] + 0 > 0 &&
                metric["playback_gamestream_video_units"] ~ /^[0-9]+$/ &&
                metric["playback_gamestream_opus_units"] ~ /^[0-9]+$/ &&
                metric["playback_video_decoded_pictures"] - metric["playback_gamestream_video_units"] > previous_video &&
                metric["playback_opus_nonquiet_packets"] - metric["playback_gamestream_opus_units"] > previous_opus)
                exit 0
            print "Expected both tracks to decode on the established WebTransport route after its peer port changed" > "/dev/stderr"
            exit 1
        }
    ' <<< "$report"
}

run_rebound_media() {
    local app_id
    local report
    app_id=$(find_app_id)
    report=$(timeout 25s "$paired_media" "$client" "$host_id" "$app_id" 4 \
        --failover --rebind-webtransport | tee "$fixture/media-rebound.log")
    printf '%s\n' "$report"
    check_rebound_media "$report"
}

start_host() {
    local name=$1
    local port=$2
    local config="$fixture/$name.conf"
    local log="$fixture/host-$name.log"
    cat > "$config" <<EOF
port = $http_port
address_family = ipv4
capture = x11
encoder = software
audio_sink = $audio_sink
upnp = disabled
enable_discovery = disabled
cert = $state/host.pem
pkey = $state/host.key
file_state = $state/hermes_state.json
file_apps = $state/apps.json
hestia_webtransport_port = $port
EOF
    if [[ $name == quic || $name == websocket || $name == repair ]]; then
        cat >> "$config" <<EOF
hestia_browser_webtransport_port = $browser_port
hestia_browser_webtransport_origin = $browser_origin
hestia_browser_webtransport_keys = [$browser_key]
EOF
    fi
    if [[ $name == websocket ]]; then
        cat >> "$config" <<EOF
hestia_browser_websocket_url = wss://127.0.0.1:$wss_port/hestia/browser/control
hestia_browser_websocket_certificate = $fixture/wss.pem
hestia_browser_websocket_private_key = $fixture/wss.key
EOF
    fi
    "$host_binary" "$config" > "$log" 2>&1 &
    host_pid=$!

    local ready=false
    for _ in {1..80}; do
        if curl --noproxy 127.0.0.1 --max-time 1 -fsS "http://127.0.0.1:$http_port/serverinfo" > /dev/null 2>&1; then
            ready=true
            break
        fi
        kill -0 "$host_pid"
        sleep 0.25
    done
    [[ $ready == true ]]
}

wait_for_listener() {
    local log=$1
    local banner=$2
    for _ in {1..80}; do
        grep -Fq "$banner" "$log" && return
        kill -0 "$host_pid"
        sleep 0.1
    done
    grep -Fq "$banner" "$log"
}

run_status() {
    local name=$1
    local port=$2
    local expected=$3
    local report
    start_host "$name" "$port"
    if [[ $port -ne 0 ]]; then
        wait_for_listener "$fixture/host-$name.log" "Hestia WebTransport status listening on UDP $port"
    fi
    report=$(timeout 20s "$paired_status" "$client" "$host_id")
    printf '%s\n' "$report"
    grep -Fq "$expected" <<< "$report"
    if [[ $port -eq 0 ]]; then
        grep -Fq 'Hermes did not advertise a supported WebTransport endpoint' <<< "$report"
    fi
    if [[ $name == interrupted ]]; then
        run_interrupted_media
    elif [[ $name == rebound ]]; then
        run_rebound_media
    elif [[ -n $paired_media ]]; then
        run_media "$port"
    fi
    stop_host
}

prepare_browser_trust() {
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 1 \
        -subj '/CN=Hestia WSS fixture CA' -addext 'basicConstraints=critical,CA:true,pathlen:0' \
        -addext 'keyUsage=critical,keyCertSign,cRLSign' \
        -keyout "$fixture/wss-ca.key" -out "$fixture/wss-ca.pem" > /dev/null 2>&1
    openssl req -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj '/CN=Hestia WSS fixture' \
        -keyout "$fixture/wss.key" -out "$fixture/wss.csr" > /dev/null 2>&1
    cat > "$fixture/wss.ext" <<EOF
basicConstraints=critical,CA:false
keyUsage=critical,digitalSignature
extendedKeyUsage=serverAuth
subjectAltName=IP:127.0.0.1
EOF
    openssl x509 -req -in "$fixture/wss.csr" -CA "$fixture/wss-ca.pem" -CAkey "$fixture/wss-ca.key" \
        -CAcreateserial -days 1 -extfile "$fixture/wss.ext" -out "$fixture/wss.pem" > /dev/null 2>&1

    # Chromium uses this database in the clean CI environment.
    local nss="$XDG_DATA_HOME/pki/nssdb"
    mkdir -p "$nss"
    certutil -N --empty-password -d "sql:$nss"
    certutil -A -d "sql:$nss" -n 'Hestia isolated WSS fixture CA' -t 'C,,' -i "$fixture/wss-ca.pem"
}

prepare_browser_repair_picture() {
    # Set a deterministic X11 pattern so the software encoder fragments an IDR.
    python3 - "$fixture/browser-repair.xbm" <<'PY'
from pathlib import Path
import random
import sys

size = 512
cell = 16
rng = random.Random(33)
pixels = bytearray()
for y in range(0, size, cell):
    row = bytes(rng.choice((0x00, 0xff)) for x in range(0, size, cell))
    doubled = b"".join(bytes((value,)) * (cell // 8) for value in row)
    pixels.extend(doubled * cell)

with Path(sys.argv[1]).open("w") as bitmap:
    bitmap.write(f"#define pattern_width {size}\n#define pattern_height {size}\n")
    bitmap.write("static unsigned char pattern_bits[] = {\n")
    for offset in range(0, len(pixels), 12):
        bitmap.write(", ".join(f"0x{value:02x}" for value in pixels[offset:offset + 12]) + ",\n")
    bitmap.write("};\n")
PY
    xsetroot -bitmap "$fixture/browser-repair.xbm" -fg '#25365a' -bg '#d3bf78'
}

check_browser_repair() {
    jq -e '
        .browser_media_status == "attached"
        and (.video_repair.erased_sequence | type == "number")
        and .video_repair.recovered == true
        and .playout.videoDecode.frames > 0
        and .playout.audioDecoded > 0
    ' "$1" >/dev/null
}

run_browser() {
    local transport=$1
    local app_id
    local report="$fixture/browser-$transport.log"
    local probe=$browser_probe
    local bindings=$browser_bindings
    local browser_flags=(--expect-transport "$transport")
    if [[ $transport == repair ]]; then
        probe=$repair_probe
        bindings=$repair_bindings
        browser_flags=(--verify-video-repair)
    elif [[ $transport == websocket ]]; then
        browser_flags+=(--websocket-only)
    fi

    start_host "$transport" 0
    wait_for_listener "$fixture/host-$transport.log" "Hestia browser WebTransport status listening on UDP $browser_port"
    if [[ $transport == websocket ]]; then
        wait_for_listener "$fixture/host-$transport.log" "Hestia browser WebSocket fallback is available"
    fi
    app_id=$(find_app_id)
    timeout 45s python3 "$probe" sample --profile "$fixture/chromium-profile" \
        --port "$browser_http_port" --probe "$paired_media" --bindings "$bindings" \
        --data-dir "$client" --host-id "$host_id" --app-id "$app_id" --seconds 5 \
        --playout \
        --browser-arg=--no-sandbox --browser-arg=--disable-dev-shm-usage \
        --browser-arg=--disable-crash-reporter --browser-arg=--no-proxy-server \
        "${browser_flags[@]}" > "$report"
    jq -e '(.gamestream.gamestream_video_sample_units | tonumber > 0) and
           (.gamestream.gamestream_opus_sample_units | tonumber > 0)' "$report" >/dev/null
    if [[ $transport == repair ]]; then
        check_browser_repair "$report"
    fi
    jq '{browser_transport,video_repair,attach_ms,video:.video.units,opus:.opus.units,
        decoded_video:.playout.videoDecode.frames,decoded_opus:.playout.audioDecoded,
        gamestream_video:.gamestream.gamestream_video_sample_units,
        gamestream_opus:.gamestream.gamestream_opus_sample_units}' "$report"
    stop_host
}

run_status enabled "$status_port" 'Paired WebTransport status ready'
run_status disabled 0 'Paired GameStream status ready'
if [[ ${HERMES_TEST_NATIVE_FAILOVER:-0} == 1 ]]; then
    test -x "$paired_media"
    run_status interrupted "$status_port" 'Paired WebTransport status ready'
    run_status rebound "$status_port" 'Paired WebTransport status ready'
fi

if [[ -n $browser_probe ]]; then
    prepare_browser_trust
    timeout 30s python3 "$browser_probe" key --profile "$fixture/chromium-profile" \
        --port "$browser_http_port" --browser-arg=--no-sandbox --browser-arg=--disable-dev-shm-usage \
        --browser-arg=--disable-crash-reporter --browser-arg=--no-proxy-server \
        > "$fixture/browser-key.json"
    browser_key=$(jq -er '.public_key | select(test("^04[0-9a-f]{128}$"))' "$fixture/browser-key.json")
    browser_origin=$(jq -er --arg expected "http://127.0.0.1:$browser_http_port" \
        '.origin | select(. == $expected)' "$fixture/browser-key.json")
    run_browser quic
    run_browser websocket
    if [[ -n $repair_probe ]]; then
        prepare_browser_repair_picture
        run_browser repair
    fi
fi
