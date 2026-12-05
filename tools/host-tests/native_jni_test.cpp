#include "../../app/src/main/cpp/native-core-virtualizer.cpp"
#include <cstdio>
#include <unistd.h>
static int failures = 0;
#define CHECK(name, cond) do { bool ok_ = (cond); std::printf("%s %s\n", ok_ ? "PASS" : "FAIL", name); if (!ok_) ++failures; } while (0)
int main() {
  JavaVM* vm = nullptr; JNIEnv* env = nullptr;
  JavaVMInitArgs args; std::memset(&args, 0, sizeof(args)); args.version = JNI_VERSION_1_8; args.ignoreUnrecognized = JNI_TRUE;
  if (JNI_CreateJavaVM(&vm, reinterpret_cast<void**>(&env), &args) != JNI_OK) { std::puts("FAIL cannot create JVM"); return 2; }
  const char* topo = "SYS_ARCH=ARM64-V9.4-A;CLUSTERS=2;C0_TYPE=Oryon-Ultra-v3:COUNT=2:FREQ=4550000:AFFINITY=0-1:POLICY=SCHED_DEADLINE;C1_TYPE=Oryon-Phoenix-v3:COUNT=6:FREQ=3800000:AFFINITY=2-7:POLICY=SCHED_NORMAL";
  const char* cache = "L1d=128KB:L1i=128KB:L2_C0=16MB:L2_C1=12MB:L3_SLC=32MB;NPU_FLOPS=45TFLOPS;VIRTUAL_GPU=Adreno-850";
  jstring jt = env->NewStringUTF(topo), jc = env->NewStringUTF(cache);

  CHECK("null topology -> false", Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(env, nullptr, nullptr, jc) == JNI_FALSE);
  CHECK("null cache -> false", Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(env, nullptr, jt, nullptr) == JNI_FALSE);
  jstring bad = env->NewStringUTF("SYS_ARCH=ARM64-V9-A;CLUSTERS=9;C0_TYPE=x:COUNT=1:FREQ=1:AFFINITY=0-0:POLICY=SCHED_NORMAL");
  CHECK("bad config -> false", Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(env, nullptr, bad, jc) == JNI_FALSE);
  std::string huge(5000, 'A');
  jstring jh = env->NewStringUTF(huge.c_str());
  CHECK("oversized string -> false", Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(env, nullptr, jh, jc) == JNI_FALSE);
  CHECK("snapshot while stopped -> null", Java_com_vcpu_subsystem_NativeCore_nativeSnapshotStats(env, nullptr) == nullptr);

  CHECK("boot through JNI wrapper", Java_com_vcpu_subsystem_AdvancedVirtualCpuService_nativeBootVirtualSubsystem(env, nullptr, jt, jc) == JNI_TRUE);
  usleep(1200000);
  jlongArray arr = Java_com_vcpu_subsystem_NativeCore_nativeSnapshotStats(env, nullptr);
  CHECK("snapshot array returned", arr != nullptr && env->GetArrayLength(arr) == static_cast<jsize>(vcpu::kStatCount));
  if (arr) { jlong v[18]; env->GetLongArrayRegion(arr, 0, 18, v); CHECK("snapshot shows 8 workers and progress", v[2] == 8 && v[10] > 0); }

  const char* text = "4550000\n";
  jbyteArray data = env->NewByteArray(8);
  env->SetByteArrayRegion(data, 0, 8, reinterpret_cast<const jbyte*>(text));
  jstring name = env->NewStringUTF("scaling_max_freq");
  jint fd = Java_com_vcpu_subsystem_NativeCore_nativeCreateMemFd(env, nullptr, name, data);
  CHECK("memfd via JNI wrapper", fd >= 0);
  if (fd >= 0) { char b[16] = {}; ssize_t n = read(fd, b, sizeof(b)); CHECK("memfd content via JNI", n == 8 && std::memcmp(b, text, 8) == 0); close(fd); }
  CHECK("memfd null args -> -1", Java_com_vcpu_subsystem_NativeCore_nativeCreateMemFd(env, nullptr, nullptr, data) == -1);

  Java_com_vcpu_subsystem_NativeCore_nativeShutdownVirtualSubsystem(env, nullptr);
  CHECK("snapshot after shutdown -> null", Java_com_vcpu_subsystem_NativeCore_nativeSnapshotStats(env, nullptr) == nullptr);
  std::printf(failures == 0 ? "ALL JNI WRAPPER TESTS PASSED\n" : "%d FAILURE(S)\n", failures);
  return failures == 0 ? 0 : 1;
}
