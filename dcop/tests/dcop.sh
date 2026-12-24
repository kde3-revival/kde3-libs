#!/bin/bash
# DCOP over D-Bus, on a private session bus: calls (with arguments, to an
# application not there, a call back during a call, delayed replies,
# timeouts, the event loop, a reply after more than 25 s), asynchronous
# calls, sends (also to NAME*), the applications (a name taken gets
# NAME-2), findObject, signals (volatile ones go with their sender),
# notifications, a call of another chain waiting while a call waits, the
# dcop command (also --user, --list-sessions, --session: a session is the
# display), two sessions kept apart, dcopserver (the bus check, --suicide)
# and dcopserver_shutdown (a KApplication exits, another session stays).
#
#   dcop.sh KDELIBS_BUILD OUTDIR
# KDELIBS_BUILD: the build directory of kdelibs (its dcop/, kdecore/ ...);
# LD_LIBRARY_PATH as the caller sets it (Qt), the build's libraries first.
set -u
B=$1 OUT=$2
B=$(cd "$B" && pwd)
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
RUN=$(mktemp -d "${TMPDIR:-/tmp}/kdcop.XXXXXX")
mkdir -p "$RUN/home/.kde3" "$RUN/tmp" "$RUN/var"; chmod 700 "$RUN/tmp" "$RUN/var"
export HOME=$RUN/home KDEHOME=$RUN/home/.kde3 KDETMP=$RUN/tmp KDEVARTMP=$RUN/var
export LD_LIBRARY_PATH=$B/dcop:$B/kdecore${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export PATH=$B/dcop:$B/dcop/client:$PATH KDE_DEBUG=1
T=$B/dcop/tests/dcoptest
unset WAYLAND_DISPLAY SESSION_MANAGER KDE_FULL_SESSION DCOPSERVER DCOPSESSION
export DISPLAY=:77 # (no X server: a session's name)
rm -f "${OUT:?}"/*.log
cat > "$RUN/bus.conf" <<CONF
<busconfig>
  <type>session</type>
  <listen>unix:path=$RUN/bus</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
CONF
dbus-daemon --config-file="$RUN/bus.conf" --nofork --nopidfile > "$OUT/dbus.log" 2>&1 &
BPID=$!
export DBUS_SESSION_BUS_ADDRESS=unix:path=$RUN/bus
for _ in $(seq 50); do [ -S "$RUN/bus" ] && break; sleep 0.1; done

PIDS=""
cleanup() {
  for p in $PIDS; do kill $p 2>/dev/null; done
  # the --suicide watcher, if it is still there
  for p in $(pgrep -u "$(id -u)" dcopserver); do
    { tr '\0' '\n' < /proc/$p/environ; } 2>/dev/null | grep -qx "KDETMP=$RUN/tmp" && kill $p
  done
  kill $BPID 2>/dev/null
  sleep 0.3; rm -rf "${RUN:?}"
}
trap cleanup EXIT

FAILS=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }
# waitfor FILE REGEXP [TENTHS]
waitfor() {
  for _ in $(seq "${3:-50}"); do grep -qE "$2" "$1" 2>/dev/null && return 0; sleep 0.1; done
  return 1
}
until_() { for _ in $(seq "$1"); do eval "$2" && return 0; sleep 0.1; done; return 1; }
# start NAME MODE APP [ARGS]: a dcoptest in the background, its log NAME.log
start() {
  local n=$1; shift
  "$T" "$@" > "$OUT/$n.log" 2>&1 &
  PIDS="$PIDS $!"
  eval "PID_$n=$!"
  waitfor "$OUT/$n.log" '^READY' || fail "$n starts"
}

check "dcopserver: the session bus is there" 'dcopserver; [ $? = 0 ]'
check "dcopserver: no session bus, it fails" \
  '! DBUS_SESSION_BUS_ADDRESS=unix:path=$RUN/nosuchbus dcopserver 2>/dev/null'

start srv server dcoptestsrv
start multi1 server dcopmulti1
start multi2 server dcopmulti2
start notifier server notifier
dcop notifier obj notify > /dev/null
sleep 0.3

# ---- the checks of dcoptest check
"$T" check dcoptestcheck dcoptestsrv > "$OUT/check.log" 2>&1 &
CPID=$!
PIDS="$PIDS $CPID"
# a call from another chain while dcoptestcheck waits for its long call
if waitfor "$OUT/check.log" '^WAITING' 600; then
  sleep 0.2
  "$T" echo dcoptestcheck chained > "$OUT/echo.log" 2>&1
fi
wait $CPID
grep -E '^(PASS|FAIL)' "$OUT/check.log"
FAILS=$((FAILS + $(grep -c '^FAIL' "$OUT/check.log")))
check "dcoptest check ran to its end" 'grep -q "a call of another chain waits" "$OUT/check.log"'
check "the call of another chain was answered" 'grep -qx "ECHO chained" "$OUT/echo.log"'
check "a send reaches the server" 'grep -q "^SLOT sent from dcoptestcheck" "$OUT/srv.log"'
check "a send to dcopmulti* reaches both" \
  'grep -q "^SLOT sent" "$OUT/multi1.log" && grep -q "^SLOT sent" "$OUT/multi2.log"'
check "a signal reaches the server's connection" 'grep -q "^SLOT signalled from dcoptestcheck" "$OUT/srv.log"'
check "notifications: registered" 'grep -qx "REGISTERED dcoptestcheck" "$OUT/notifier.log"'
check "notifications: removed when the client exits" \
  'until_ 30 "grep -qx \"REMOVED dcoptestcheck\" \"$OUT/notifier.log\""'
check "notifications: a rename" \
  'grep -qx "REMOVED dcoptestsrv-2" "$OUT/notifier.log" && grep -qx "REGISTERED renamed" "$OUT/notifier.log"'
check "notifications: not of the notified application itself" '! grep -qE "^(REGISTERED|REMOVED) notifier$" "$OUT/notifier.log"'

# ---- the dcop command
dcop > "$OUT/dcop-list.log" 2>&1
check "dcop lists the applications" \
  'grep -qx dcoptestsrv "$OUT/dcop-list.log" && grep -qx dcopmulti1 "$OUT/dcop-list.log"'
check "dcop lists an application's objects" 'dcop dcoptestsrv | grep -qx obj'
check "dcop calls a function" '[ "$(dcop dcoptestsrv obj echo hello)" = hello ]'
check "dcop calls with arguments" '[ "$(dcop dcoptestsrv obj add 40 2)" = 42 ]'
check "dcop to an application not there fails" '! dcop nosuchapp obj echo x > /dev/null 2>&1'
check "dcop DCOPRef" '[ "$(dcop "DCOPRef(dcoptestsrv,obj)" echo ref)" = ref ]'
check "dcopfind" 'dcopfind "dcopmulti*" obj | grep -q "^DCOPRef(dcopmulti[12],obj)$"'
check "dcopfind -a" '[ "$(dcopfind -a dcopmulti2 obj)" = dcopmulti2 ]'

# ---- two sessions: the display keeps them apart
DISPLAY=:78 start srv78 server dcoptestsrv
check "another session's application is not listed" '! dcop | grep -qx "dcoptestsrv-2"'
check "the same name in two sessions" '[ "$(DISPLAY=:78 dcop | grep -c "^dcoptestsrv$")" = 1 ]'
check "dcop --list-sessions" \
  'dcop --user "$(id -un)" --list-sessions > "$OUT/sessions.log"; grep -qx "  :77" "$OUT/sessions.log" && grep -qx "  :78" "$OUT/sessions.log"'
check "dcop --user --session" \
  '[ "$(dcop --user "$(id -un)" --session :78 dcoptestsrv obj echo s78)" = s78 ]'
check "dcop --user: two sessions need --session" \
  '! dcop --user "$(id -un)" dcoptestsrv obj echo x > /dev/null 2>&1'
check "dcop --user --all-sessions" \
  '[ "$(dcop --user "$(id -un)" --all-sessions dcoptestsrv obj echo all | grep -c ^all$)" = 2 ]'
check "dcop --all-users" \
  '[ "$(dcop --all-users --all-sessions dcoptestsrv obj echo every | grep -c ^every$)" = 2 ]'

# ---- volatile connections go with their sender
start volsend server volsender
start volrecv server volrecv
start stayrecv server stayrecv
dcop volrecv obj connectTo volsender true > /dev/null
dcop stayrecv obj connectTo volsender false > /dev/null
dcop volsender obj emitSig first > /dev/null
check "a volatile connection" 'waitfor "$OUT/volrecv.log" "^SLOT first from volsender"'
check "a lasting connection" 'waitfor "$OUT/stayrecv.log" "^SLOT first from volsender"'
dcop volsender obj quit > /dev/null
until_ 30 '! dcop | grep -qx volsender'
start volsend2 server volsender
dcop volsender obj emitSig second > /dev/null
check "a lasting connection: the new sender's signal" 'waitfor "$OUT/stayrecv.log" "^SLOT second from volsender"'
check "a volatile connection went with its sender" '! grep -q "^SLOT second" "$OUT/volrecv.log"'

# ---- a reply after more than 25 s (the bus's reply timeout is not DCOP's)
check "a delayed reply after 30 s" '[ "$(dcop dcoptestsrv obj delayed 30000 2>&1)" = 30000 ]' 2>/dev/null

# ---- dcopserver --suicide: kdeinit outside a KDE session
DISPLAY=:79 start s79 server suicidesrv
DISPLAY=:79 start k79 kapp suicidekapp
DISPLAY=:79 dcop --no-user-time suicidekapp obj daemon > /dev/null
check "dcopserver --suicide starts its watcher" 'DISPLAY=:79 dcopserver --suicide; [ $? = 0 ]'
check "the watcher keeps the session while an application runs" \
  'sleep 1; ! grep -q SHUTDOWN "$OUT/k79.log"'
DISPLAY=:79 dcop suicidesrv obj quit > /dev/null
check "10 s after the last application the daemons end" 'waitfor "$OUT/k79.log" "^SHUTDOWN" 150'
check "the daemon (a KApplication) exited" 'until_ 30 "! kill -0 $PID_k79 2>/dev/null"'

# ---- dcopserver_shutdown: the end of a session
start kapp kapp kappapp
check "dcopserver_shutdown --wait" 'dcopserver_shutdown --wait; [ $? = 0 ]'
check "a KApplication exits (shutDown)" 'grep -q "^SHUTDOWN" "$OUT/kapp.log" && ! kill -0 $PID_kapp 2>/dev/null'
check "the session's applications are gone" '[ -z "$(dcop 2>/dev/null)" ]'
check "another session stays" '[ "$(DISPLAY=:78 dcop dcoptestsrv obj echo still)" = still ]'

echo "FAILS $FAILS"
[ $FAILS = 0 ]
