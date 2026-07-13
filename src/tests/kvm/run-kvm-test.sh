#!/usr/bin/env bash

set -e

DIRNAME="$(dirname "$0")"
TEST_ENV="$1"
WRAPPER="$2"
WRAPPER_ARGS="$3"
TEST_RESULT="$4"

export XDG_RUNTIME_DIR="/tmp/sub-runtime-dir-$UID"
export GSETTINGS_SCHEMA_DIR="$PWD/build/data"
export G_SLICE="always-malloc"
export MALLOC_CHECK_="3"
export NO_AT_BRIDGE="1"
export GTK_A11Y="none"
export MALLOC_PERTURB_="123"

mkdir -p -m 700 $XDG_RUNTIME_DIR

# vfio-handoff: capture core dumps to the shared build dir for offline analysis.
if [ -n "$MUTTER_TEST_COREDUMP_DIR" ]; then
  ulimit -c unlimited
  echo "/tmp/core.%e.%p" > /proc/sys/kernel/core_pattern 2>/dev/null || true
fi

glib-compile-schemas $GSETTINGS_SCHEMA_DIR
$DIRNAME/install-udev-rules.sh

# vfio-handoff: optionally create a second vkms card via configfs for two-GPU tests.
if [ -n "$MUTTER_TEST_SECOND_VKMS" ]; then
  CFG=/sys/kernel/config
  mountpoint -q "$CFG" 2>/dev/null || mount -t configfs none "$CFG"
  D="$CFG/vkms/mtsecond"
  if [ ! -d "$D" ]; then
    mkdir -p "$D/planes/plane0" "$D/planes/plane1" "$D/crtcs/crtc0" "$D/encoders/encoder0" "$D/connectors/connector0"
    ln -s "$D/crtcs/crtc0" "$D/planes/plane0/possible_crtcs/crtc0"
    ln -s "$D/crtcs/crtc0" "$D/planes/plane1/possible_crtcs/crtc0"
    ln -s "$D/crtcs/crtc0" "$D/encoders/encoder0/possible_crtcs/crtc0"
    ln -s "$D/encoders/encoder0" "$D/connectors/connector0/possible_encoders/encoder0"
    echo 1 > "$D/planes/plane0/type"
    echo 2 > "$D/planes/plane1/type"
    echo 1 > "$D/enabled"
    udevadm settle 2>/dev/null || sleep 1
  fi
  # Make the default vkms card (not the configfs one) the preferred primary, so
  # the configfs card is a clean secondary that can be disconnected/removed
  # without triggering a runtime primary-GPU change.
  cat > /run/udev/rules.d/71-mutter-vkms-primary.rules << 'EOF'
ACTION=="add|change", SUBSYSTEM=="drm", KERNEL=="card*", KERNELS=="vkms", TAG+="mutter-device-preferred-primary"
EOF
  udevadm control --reload-rules 2>/dev/null || true
  udevadm trigger --subsystem-match=drm 2>/dev/null || true
  udevadm settle 2>/dev/null || sleep 1
fi

status=0
"$WRAPPER" $WRAPPER_ARGS env $TEST_ENV "${@:5}" || status=$?

# vfio-handoff: copy any core dumps out of the guest-local tmpfs to the shared dir.
if [ -n "$MUTTER_TEST_COREDUMP_DIR" ]; then
  cp /tmp/core.* "$MUTTER_TEST_COREDUMP_DIR/" 2>/dev/null || true
fi

echo $status > $TEST_RESULT
