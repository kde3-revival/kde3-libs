# DCOP over D-Bus, tested: dcop.sh runs dcoptest on a private bus
kde3_add_executable(dcoptest NO_INSTALL
  SOURCES
    dcoptest.cpp
  MOC
    dcoptest.h
  LINK
    kdecore
)
