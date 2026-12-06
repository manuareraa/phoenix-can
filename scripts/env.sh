# Shared settings for the scripts in this folder (sourced, not run). Override any of them in the environment.
#   QNX_SDP  QNX SDP 8.0 install folder (holds qnxsdp-env.sh)      default: ~/qnx800
#   VM_IP    address of the QNX 8.0 QEMU target                     default: asked from $VM_SH if set
#   ARCH     x86_64 (default) | aarch64le: which build/<ARCH> and SDP target/qnx/<ARCH> to deploy
#   VM_USER  login on the target (needs passwordless sudo)          default: qnxuser
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
VM_USER="${VM_USER:-qnxuser}"
#   ARCH     target CPU: x86_64 (default) or aarch64le (QEMU "virt" guest from scripts/vm-aarch64.sh, use VM_USER=root)
ARCH="${ARCH:-x86_64}"
if [ -z "${VM_IP:-}" ] && [ -n "${VM_SH:-}" ] && [ -f "$VM_SH" ]; then
    VM_IP="$(bash "$VM_SH" ip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | head -1)"
fi
VM_IP="${VM_IP:-}"
[ -f "$QNX_SDP/qnxsdp-env.sh" ] || { echo "FAIL: $QNX_SDP/qnxsdp-env.sh not found; set QNX_SDP to your SDP 8.0 folder"; exit 1; }
[ -n "$VM_IP" ] || { echo "FAIL: set VM_IP to the address of the QNX 8.0 QEMU target"; exit 1; }
V="$VM_USER@$VM_IP"
# One test at a time per target: every script stops, starts and kills Phoenix processes on the VM,
# so two runs at once would wreck each other's results. Wait up to 15 min for the lock (held until
# the script exits); nested scripts (campaign.sh) inherit it through PHOENIX_VM_LOCK.
if [ "${PHOENIX_VM_LOCK:-}" != "$VM_IP" ] && command -v flock >/dev/null; then
    exec 9>"/tmp/phoenix-vm-$VM_IP.lock"
    flock -w 900 9 || { echo "FAIL: another Phoenix test is still using $VM_IP (lock /tmp/phoenix-vm-$VM_IP.lock)"; exit 1; }
    export PHOENIX_VM_LOCK="$VM_IP"
fi
