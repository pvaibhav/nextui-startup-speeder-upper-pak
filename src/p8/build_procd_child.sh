#!/bin/sh
# Reproducible static arm64 build of OpenWrt 2016 procd for non-PID-1 child mode.
# Three changes vs upstream 2016-02-09:
#   1. Call service_init() in the non-PID-1 path (stock procd crashes on first service call).
#   2. Backport upstream libubox runqueue use-after-free fix (runqueue_start_next(q)).
#   3. Reduce ubus connect retry delay from 1000 ms to 10 ms.
set -eu
apk add -q git gcc musl-dev linux-headers json-c-dev cmake make >/dev/null
cd /tmp
cl() {
	git clone -q "https://github.com/openwrt/$1" "$1" || git clone -q "https://git.openwrt.org/project/$1.git" "$1"
	(cd "$1" && git checkout -q "$(git rev-list -1 --before=2016-02-09 HEAD)")
}
cl libubox
cl ubus
cl procd
cp /usr/lib/libjson-c.a . 2>/dev/null || {
	git clone -q --depth 1 -b json-c-0.17 https://github.com/json-c/json-c jc
	mkdir jcb
	(cd jcb && cmake -DBUILD_SHARED_LIBS=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5 ../jc >/dev/null && make -s json-c >/dev/null && cp libjson-c.a ..)
}
sed -i 's/runqueue_start_next(t->q);/runqueue_start_next(q);/' libubox/runqueue.c
cd procd
sed -i 's/^\tif (getpid() != 1)$/\tif (getpid() != 1) {\n\t\tservice_init();/; s/^\t\tprocd_connect_ubus();$/\t\tprocd_connect_ubus();\n\t}/' procd.c
grep -q service_init procd.h || sed -i '1,/#include "procd.h"/s/#include "procd.h"/#include "procd.h"\nvoid service_init(void);/' procd.c
sh make_syscall_h.sh cc > syscall-names.h 2>/dev/null || true
sh make_capabilities_h.sh cc > capabilities-names.h 2>/dev/null || true
SR=$(sed -n '/^SET(SOURCES procd/,/)/p' CMakeLists.txt | tr -d '()' | sed 's/SET//;s/SOURCES//' | tr '\n' ' ')
sed -i 's/ubus_timer, 1000)/ubus_timer, 10)/' ubus.c
LU="uloop.c blob.c blobmsg.c list.c utils.c ustream.c ustream-fd.c vlist.c safe_list.c runqueue.c md5.c kvlist.c ulog.c avl.c avl-cmp.c usock.c blobmsg_json.c json_script.c"
L=""
for f in $LU; do [ -f "../libubox/$f" ] && L="$L ../libubox/$f"; done
gcc -include sys/sysmacros.h -static -Os -s -std=gnu99 -Wimplicit-function-declaration -Wint-conversion \
	-D_GNU_SOURCE -DUBUS_UNIX_SOCKET='"/var/run/ubus.sock"' -DUBUS_MAX_MSGLEN=1048576 -DJSONC \
	-I/usr/include/json-c -I. -I/tmp -I/tmp/ubus \
	$SR $L ../ubus/libubus.c ../ubus/libubus-io.c ../ubus/libubus-obj.c \
	../ubus/libubus-sub.c ../ubus/libubus-req.c ../ubus/libubus-acl.c ../libjson-c.a \
	-o /out/procd-child
ls -la /out/procd-child
