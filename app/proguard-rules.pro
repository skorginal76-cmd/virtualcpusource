# JNI binds by symbol name: classes that declare native methods must keep their names.
-keepclasseswithmembernames class * {
    native <methods>;
}
-keep class com.vcpu.subsystem.NativeCore { *; }
