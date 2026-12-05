CLEAN PRODUCTION BUILD - alt-screen map + route guidance + iPhone battery + cover art
=====================================================================================

INSTALL
  1. From THIS folder:
       DEV=192.168.18.9 ./install.sh
       curl -s -G --data-urlencode 'cmd=rm -f /etc/hook/native111.off /mnt/UDISK/hook/native111.off /mnt/UDISK/hook/bridge.off' http://192.168.18.9/cgi-bin/shell.cgi
  2. Power-cycle the dongle (unplug / replug), connect CarPlay.
  3. Confirm: map shows on the cluster; navigate a route and the native arrow appears.