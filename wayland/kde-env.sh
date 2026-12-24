# Source: the environment of a throw-away KDE 3 installation for the
# Wayland tests (everything temporary: HOME, KDEHOME, KDETMP, KDEVARTMP).
#   KDE3_PREFIX  the installation (default /var/tmp/kde3-wl-build/prefix)
#   KWTMP        the temporary tree (default $TMPDIR/kw; keep it short:
#                Wayland and ICE socket paths have a 108 byte limit)
P=${KDE3_PREFIX:-/var/tmp/kde3-wl-build/prefix}
export KWTMP=${KWTMP:-${TMPDIR:-/tmp}/kw}
export HOME=$KWTMP/home KDEHOME=$KWTMP/home/.kde3 KDETMP=$KWTMP/tmp KDEVARTMP=$KWTMP/var
mkdir -p $HOME $KDEHOME $KDETMP $KDEVARTMP
chmod 700 $KDETMP $KDEVARTMP
export KDEDIRS=$P KDEDIR=$P PATH=$P/bin:/usr/bin:/bin
# the libraries of this prefix first (the binaries may have a RUNPATH to
# another), then the caller's (kde3-qt's, if not where the RUNPATH says)
export LD_LIBRARY_PATH=$P/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
export XDG_DATA_DIRS=$P/share:/usr/share XDG_CONFIG_DIRS=$P/etc/xdg:/etc/xdg
unset KDE_FULL_SESSION SESSION_MANAGER KDE_SESSION_UID
