#!/bin/bash
# Post-process a mkqnximage aarch64le image: the SDP has no devb-virtio for aarch64le, so the disk image
# (output/disk-qemu) rides inside the IFS, is copied to RAM at boot and served by devb-loopback.
# Result: output/ifs-ext.bin (boot this with QEMU -kernel).   usage: mk-ifs-ext.sh <image dir>
set -euo pipefail
D="${1:?image dir}"; cd "$D"
python3 - <<'PY'
import re
b=open('output/build/ifs.build').read()
st=open('output/build/startup.sh').read()
st,n=re.subn(r'^\s*devb-virtio .*$', '''# Phoenix aarch64: devb-virtio is not in the SDP for aarch64le; disk image from the IFS -> RAM -> devb-loopback
dd if=/proc/boot/disk.img of=/dev/shmem/disk.img bs=1M 2>/dev/null
devb-loopback loopback rw,fd=/dev/shmem/disk.img blk cache=16M,auto=partition''', st, flags=re.M)
assert n==1, "devb-virtio line not found"
st=st.replace('/dev/hd0','/dev/lo0')
open('output/build/startup-a64.sh','w').write(st)
mf=open('output/build/mount_fs.sh').read().replace('/dev/hd0','/dev/lo0')
# the loopback device has no hardware SYNC: tell fs-qnx6 (doc: fs-qnx6.so, option sync=)
mf=re.sub(r'mount -t qnx6( -o noatime)?', lambda m: 'mount -t qnx6 -o '+('noatime,' if m.group(1) else '')+'sync=optional', mf)
open('output/build/mount_fs-a64.sh','w').write(mf)
b=b.replace('startup.sh=output/build/startup.sh','startup.sh=output/build/startup-a64.sh').replace('mount_fs.sh=output/build/mount_fs.sh','mount_fs.sh=output/build/mount_fs-a64.sh')
b=b.replace("[-autolink]\n","[-autolink]\n[perms=0444] disk.img=output/disk-qemu\nsbin/devb-loopback\n",1)
open('output/build/ifs-ext.build','w').write(b)
PY
mkifs output/build/ifs-ext.build output/ifs-ext.bin 2>&1 | { grep -v "^Warning: Host\|cannot find entry" || true; } | tail -5
ls -la output/ifs-ext.bin
