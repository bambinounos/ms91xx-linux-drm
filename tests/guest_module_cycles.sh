#!/bin/sh
# Run only as PID 1 in a disposable guest without USB passthrough.
set -eu
[ "$$" = 1 ] || exit 2
for bad in initial_device_count=4 initial_pipeline_count=0 initial_pipeline_count=5; do
    if insmod /usbdisp_drm.ko "$bad"; then exit 1; fi
    test ! -e /sys/devices/usbevdi
done
for i in $(seq 1 32); do
    insmod /usbdisp_drm.ko vblank_timer_ms=1 initial_pipeline_count=$((1+i%4)) initial_device_count=$((1+i%3))
    insmod /usbdisp_usb.ko
    test -e /sys/class/drm/card0
    usleep 40000
    rmmod usbdisp_usb
    rmmod usbdisp_drm
    test ! -e /sys/class/drm/card0
    test ! -e /sys/devices/usbevdi
    echo CYCLE:$i
done
echo PASS-UNLOAD
