#!/system/bin/sh
# NEMESIS postinstall (also after an update). The overlay helper only gets the register access it
# needs (CAP_SYS_RAWIO) when NEMESIS starts it at boot, so after an install the camera picture can
# show over Android Auto and CarPlay until the next reboot.
#
# NEMESIS 1.17 runs installs as queue jobs (NEMESIS_JOB set) and turns a hook's reboot into a
# request: when the queue is done, NEMESIS Manager counts down 25 s with "Restart Now" and
# "Later". Outside a job, `nemesis reboot` reboots at once, and NEMESIS 1.16 has no such command,
# so only ask from inside a job.
cd /data/nemesis/apps/dashcam || exit 0
. ./scripts/common.sh

[ -n "$NEMESIS_JOB" ] || exit 0
# The helper does nothing on another display layout (svc/overlay.sh, native/overlay.c).
[ -d /proc/device-tree/fbdisplay@12000000/fbdisplay0@12000000 ] || exit 0
if "$NEMESIS" reboot > /dev/null 2>&1; then
    log "postinstall: asked NEMESIS for a reboot to turn on the camera overlay fix"
else
    log "postinstall: WARN: couldn't ask NEMESIS for a reboot; reboot to turn on the overlay fix"
fi
exit 0
