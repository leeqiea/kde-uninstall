#!/bin/sh
set -eu
binary=$1
root=$(mktemp -d)
trap '/bin/rm -rf "$root"' EXIT
mkdir -p "$root/bin" "$root/data/applications"
export HOME="$root" XDG_DATA_HOME="$root/data" PATH="$root/bin" LOG="$root/log"
desktop="$XDG_DATA_HOME/applications/test app.desktop"
printf '[Desktop Entry]\nName=Test\nType=Application\nExec=sample\n' > "$desktop"

stub() {
    printf '#!/bin/sh\n%s\n' "$2" > "$PATH/$1"
    /bin/chmod +x "$PATH/$1"
}

stub dpkg-query 'echo "sample: $2"'
stub pkexec '
    [ "$1" = --disable-internal-agent ] || exit 2
    echo auth >> "$LOG"
    [ -z "$CANCEL" ] || exit 126
    shift
    exec "$@"'
stub apt-get 'echo "$*" >> "$LOG"'
stub snap 'echo "$*" >> "$LOG"; exit "${SNAP_STATUS:-0}"'
for program in sudo konsole x-terminal-emulator gnome-terminal; do
    stub "$program" 'echo unexpected >> "$LOG"; exit 1'
done
stub kdialog 'echo error-dialog >> "$LOG"'

run() {
    : > "$LOG"
    "$binary" --uninstall-desktop "$desktop"
}

# Root skips Polkit. Only the stub package managers are reachable via PATH.
prefix=''
if [ "$(/usr/bin/id -u)" != 0 ]; then
    prefix='auth
'
    CANCEL=1 run
    [ "$(/bin/cat "$LOG")" = auth ]
fi
run
[ "$(/bin/cat "$LOG")" = "${prefix}remove -y --no-purge --no-auto-remove sample" ]

printf 'X-SnapInstanceName=sample\n' >> "$desktop"
run
[ "$(/bin/cat "$LOG")" = "${prefix}save sample
remove sample" ]
if SNAP_STATUS=1 run 2>/dev/null; then exit 1; fi
[ "$(/bin/cat "$LOG")" = "${prefix}save sample
error-dialog" ]

if [ -n "$prefix" ]; then
    /bin/rm "$PATH/pkexec"
    if run 2>/dev/null; then exit 1; fi
    [ "$(/bin/cat "$LOG")" = error-dialog ]
fi
