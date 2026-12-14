#!/system/bin/sh
# Shows whether the running CarPlay process holds the 10 s wait (toast),
# and copies the status and the log to USB (cp10s-logs/<date-time>/) when a stick is mounted.
ID=local.carplay.wait10s
D=/data/nemesis/apps/$ID
L=/data/nemesis/logs/$ID
B=$D/bin/cpprobe
mkdir $L 2>/dev/null
chmod 755 $B 2>/dev/null

R=$L/status.txt
{
    echo "== CarPlay 10s Frame Wait status $($B stamp)"
    echo "-- head unit"
    for p in ro.build.display.id ro.build.version.incremental ro.build.date ro.product.model ro.product.name ro.product.device persist.sys.timezone; do
        echo "$p=$(getprop $p)"
    done
    echo "-- result"
    $B fixstatus
    echo "-- libCarPlayCore.so (file)"
    $B scan
    echo "-- libCarPlayCore.so (running processes)"
    $B mem
    echo "-- service"
    /system/xbin/nemesis service status $ID/fix
} > $R 2>&1

mounted() {
    while read -r _dev _mp _rest; do
        [ "$_mp" = "$1" ] && return 0
    done < /proc/mounts
    return 1
}

U=
for d in /storage/usb0 /storage/usb1 /storage/usb2 /mnt/media_rw/usb0 /mnt/media_rw/usb1; do
    if mounted "$d"; then
        mkdir "$d/cp10s-logs" 2>/dev/null
        if [ -d "$d/cp10s-logs" ]; then
            U=$d/cp10s-logs
            break
        fi
    fi
done

$B fixstatus
if [ -n "$U" ]; then
    S=$($B stamp)
    mkdir "$U/$S" 2>/dev/null
    for f in status.txt events.log events.1.log fix.log; do
        [ -f "$L/$f" ] && cat "$L/$f" > "$U/$S/$f"
    done
    sync
    echo "USB 저장: cp10s-logs/$S"
fi
