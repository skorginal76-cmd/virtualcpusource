#!/bin/bash
# Host-side checks for the native core. Needs g++ 13+ and a JDK (jni.h, libjvm.so).
set -e
cd "$(dirname "$0")"
JH="${JAVA_HOME:-$(dirname "$(dirname "$(readlink -f "$(command -v javac)")")")}"
INC="-Istub -I$JH/include -I$JH/include/linux"
echo "== ASan + UBSan =="
g++ -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined $INC native_runtime_test.cpp -lpthread -o /tmp/vcpu_asan
/tmp/vcpu_asan 2>/dev/null | tail -1
echo "== TSan =="
g++ -std=c++20 -O1 -g -fsanitize=thread $INC native_runtime_test.cpp -lpthread -o /tmp/vcpu_tsan
/tmp/vcpu_tsan 2>/dev/null | tail -1
echo "== JNI wrappers in a real JVM =="
g++ -std=c++20 -O1 -g $INC native_jni_test.cpp -L"$JH/lib/server" -ljvm -lpthread -o /tmp/vcpu_jni
LD_LIBRARY_PATH="$JH/lib/server:$JH/lib" /tmp/vcpu_jni 2>/dev/null | tail -1
