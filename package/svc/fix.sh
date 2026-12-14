#!/system/bin/sh
# Watches for processes that load libCarPlayCore.so and changes the 200 ms frame wait
# to 10 s in their memory. /system/lib/libCarPlayCore.so itself is never written.
ID=local.carplay.wait10s
D=/data/nemesis/apps/$ID
L=/data/nemesis/logs/$ID
mkdir $L 2>/dev/null
chmod 755 $D/bin/cpprobe 2>/dev/null
exec $D/bin/cpprobe fix $L
