#!/system/bin/sh
# cwd = /data/nemesis/apps/local.carplay.wait10s
chmod 755 bin/cpprobe bin/status.sh svc/fix.sh
mkdir /data/nemesis/logs/local.carplay.wait10s 2>/dev/null
./bin/cpprobe version >/dev/null 2>&1 || { echo "cpprobe does not run on this unit"; exit 1; }
exit 0
