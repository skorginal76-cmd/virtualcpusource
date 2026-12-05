# Virtual CPU Subsystem

Kotlin + C++20 (JNI) Android uygulaması. Konfigürasyon string'lerinden sanal bir CPU topolojisi
okur (varsayılan profil: SM8850, 2 x Oryon-Ultra-v3 + 6 x Oryon-Phoenix-v3), bunu değişmez bir
kayıt defterine yükler, native tarafta sanal çekirdek başına bir iş parçacığı çalıştırır ve
`/proc/cpuinfo` ile `/sys/devices/system/cpu/...` dosyaları için üretilmiş içerik sunar.

## Kapsam ve sınırlar

Bu uygulama root'suz çalışır ve sistemi değiştirmez.

- Sanal değerleri yalnızca `VfsCpuInterceptor` ve `VirtualSystemProperties` üzerinden okuyan kod görür.
  Diğer uygulamalar, `getprop`, Ayarlar, CPU-Z ve benchmark uygulamaları gerçek donanımı görmeye
  devam eder. Sistem genelinde değer değiştirmek root veya kernel düzeyinde değişiklik gerektirir;
  bu proje bunu yapmaz ve Android güvenlik kısıtlarını aşmaya çalışmaz.
- `SCHED_DEADLINE`, `SCHED_FIFO` ve `SCHED_RR` için `CAP_SYS_NICE` gerekir. Root'suz cihazda
  istekler reddedilir; merdiven `nice -20`'ye, sonra varsayılan sınıfa düşer. Sonuç uygulama
  ekranında "scheduling classes" satırında görünür.
- Önbellek gecikmeleri simüle edilmez: heap bölgeleri cache string'indeki boyutlarda ayrılır ve
  host donanımının gerçek gecikmesi ölçülür. Her bölgenin yalnızca ilk 8 MiB'ı fiziksel belleğe
  alınır (`kMaxWarmBytes`).
- Her işçi iş parçacığı en fazla %5 görev döngüsüyle çalışır ve mutlak süreye kadar uyur;
  spin beklemeleri sınırlıdır ve `sched_yield()` çağırır.
- Alt süreçler (ProcessBuilder, shell) gerçek çekirdekle konuşur; bu proje onları yakalamaz.

## Yapı

```
app/src/main/java/com/vcpu/subsystem/
  VirtualConfig.kt                 model, regex ayrıştırıcı, değişmez kayıt defteri
  AdvancedVirtualCpuService.kt     foreground service (specialUse), tek JNI kayıt çağrısı
  VfsCpuInterceptor.kt             /proc/cpuinfo ve sysfs CPU yolları için sanal dosya katmanı
  NativeCore.kt                    JNI yüzeyi + istatistik modeli
  BootReceiver.kt                  yeniden başlatmada, yalnızca kullanıcı çalışır bıraktıysa
  MainActivity.kt                  durum ekranı: gerçek ve sanal okuma yan yana
app/src/main/cpp/
  native-core-virtualizer.cpp      C++20 çekirdek (ayrıştırıcı, işçi havuzu, cache/coherency modeli)
  CMakeLists.txt                   -O3 -flto, log/android/atomic, 16 KB sayfa hizası
tools/host-tests/                  native çekirdek için host testleri
```

## Derleme

Android Studio veya `gradle :app:assembleDebug` (AGP 8.7.3, compileSdk 35, NDK 26.3, minSdk 26,
yalnızca arm64-v8a). GitHub Actions için `.github/workflows/build-apk.yml` hazır.

## Testler

- Kotlin ayrıştırıcı, kayıt defteri ve VFS: 35 kontrol, host JVM üzerinde geçti.
- Native çekirdek: ASan + UBSan ve TSan altında yaşam döngüsü, istatistik ve memfd testleri geçti
  (`tools/host-tests/run.sh`); JNI sarmalayıcıları gerçek bir JVM içinde test edildi.
- Cihazda (bionic) çalıştırılmadı. Gradle yapılandırması hazırlandı ama bu ortamda derlenemedi;
  teslim edilen APK aynı kaynaklardan elle (kotlinc, dx, aapt, clang) üretildi.
