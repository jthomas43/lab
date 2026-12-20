#!/bin/sh
# Builds the Android agent app: agents/android-aarch64/lab-agent.apk
#
# The app carries lab-agent and iperf3, both linked statically against musl so
# they need nothing from the phone. iperf is downloaded and built under
# builds/android/ the first time.
#
# Needs: sudo apt install openjdk-21-jdk-headless aapt apksigner zipalign \
#            dalvik-exchange google-android-platform-34-installer musl-tools
#
# Install on a phone with:  adb install -r agents/android-aarch64/lab-agent.apk
set -eu

IPERF=iperf-3.20
IPERF_SHA256=3acc572d1ecca4e0b20359c7bf0132ddc80d982efeee20c86f6726a9a6094388
PACKAGE=net.lab.agent
APP_HOME=/data/data/$PACKAGE/files
ANDROID_JAR=${ANDROID_JAR:-/usr/lib/android-sdk/platforms/android-34/android.jar}

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
arch=$(uname -m)
work=$root/builds/android
agent=$root/agents/android-$arch/lab-agent
apk=$root/agents/android-$arch/lab-agent.apk
case $arch in
    aarch64) abi=arm64-v8a ;;
    x86_64) abi=x86_64 ;;
    *) echo "build.sh: no Android ABI for $arch" >&2; exit 1 ;;
esac

mkdir -p "$work/src"
make -s -C "$root/src" "$agent"

# pwshim.o stands in for the user database Android does not have, and for the
# system calls it forbids apps. A change to it means linking iperf3 again.
cd "$work/src"
musl-gcc -O2 -Wall -Wextra -DLAB_DEFAULT_HOME="\"$APP_HOME\"" -c "$here/pwshim.c" -o pwshim.o.new
cmp -s pwshim.o.new pwshim.o || mv pwshim.o.new pwshim.o
rm -f pwshim.o.new

# iperf3 ----------------------------------------------------------------------
# For the lab's iperf test. Linked with pwshim.o: its server calls accept().
cd "$work/src"
if [ ! -f $IPERF/Makefile ]; then
    if [ ! -f $IPERF.tar.gz ]; then
        curl -sSfO https://downloads.es.net/pub/iperf/$IPERF.tar.gz
    fi
    echo "$IPERF_SHA256  $IPERF.tar.gz" | sha256sum -c -
    rm -rf $IPERF && tar xzf $IPERF.tar.gz
    (cd $IPERF && CC=musl-gcc CFLAGS=-O2 LDFLAGS=-static LIBS="$work/src/pwshim.o" ./configure \
        --disable-shared --enable-static-bin --without-openssl --without-sctp >"$work/iperf-configure.log" 2>&1)
fi
[ $IPERF/src/iperf3 -nt pwshim.o ] || rm -f $IPERF/src/iperf3
make -C $IPERF -j"$(nproc)" >"$work/iperf-make.log" 2>&1 || { tail -20 "$work/iperf-make.log"; exit 1; }

# The app ---------------------------------------------------------------------
stage=$work/apk
rm -rf "$stage" && mkdir -p "$stage/classes" "$stage/pkg/lib/$abi"

# Android only unpacks, and only lets an app run, files named lib*.so.
strip -o "$stage/pkg/lib/$abi/liblabagent.so" "$agent"
strip -o "$stage/pkg/lib/$abi/libiperf3.so" "$work/src/$IPERF/src/iperf3"

javac -nowarn -Xlint:-options -source 8 -target 8 -bootclasspath "$ANDROID_JAR" \
    -d "$stage/classes" "$here"/java/net/lab/agent/*.java
dalvik-exchange --dex --output="$stage/pkg/classes.dex" "$stage/classes"

aapt package -f -M "$here/AndroidManifest.xml" -I "$ANDROID_JAR" -F "$stage/unaligned.apk"
(cd "$stage/pkg" && aapt add ../unaligned.apk classes.dex lib/$abi/*.so >/dev/null)
zipalign -f 4 "$stage/unaligned.apk" "$stage/aligned.apk"

# A fixed signing key, so a new build installs over the old one. It is not a
# secret worth protecting: the app is only ever installed by hand.
keystore=$work/signing.keystore
if [ ! -f "$keystore" ]; then
    keytool -genkeypair -keystore "$keystore" -storepass labagent -keypass labagent -alias lab \
        -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=lab agent" >/dev/null 2>&1
fi
apksigner sign --ks "$keystore" --ks-pass pass:labagent --key-pass pass:labagent --out "$apk" "$stage/aligned.apk"
rm -f "$apk.idsig"
echo "built $apk"
