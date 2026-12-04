# Shared settings for the scripts in this folder (sourced, not run). Override any of them in the environment.
#   QNX_SDP  QNX SDP 8.0 install folder (holds qnxsdp-env.sh)      default: ~/qnx800
#   VM_IP    address of the QNX 8.0 QEMU target                     default: asked from $VM_SH if set
#   VM_USER  login on the target (needs passwordless sudo)          default: qnxuser
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
VM_USER="${VM_USER:-qnxuser}"
if [ -z "${VM_IP:-}" ] && [ -n "${VM_SH:-}" ] && [ -f "$VM_SH" ]; then
    VM_IP="$(bash "$VM_SH" ip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | head -1)"
fi
VM_IP="${VM_IP:-}"
[ -f "$QNX_SDP/qnxsdp-env.sh" ] || { echo "FAIL: $QNX_SDP/qnxsdp-env.sh not found; set QNX_SDP to your SDP 8.0 folder"; exit 1; }
[ -n "$VM_IP" ] || { echo "FAIL: set VM_IP to the address of the QNX 8.0 QEMU target"; exit 1; }
V="$VM_USER@$VM_IP"
