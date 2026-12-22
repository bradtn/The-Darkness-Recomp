# NativeActivity shell (libdarkrecomp.so). Packaged into an APK without
# Gradle by tools/android/package_apk.sh; see app/android/README.md.
# Same extra app sources as the macOS DarkRecomp target (cmake/MacOS.cmake).
# The glue is C; enable_language in platform/android does not reach this sibling.
enable_language(C)
set(DARK_APP_GLUE "${ANDROID_NDK}/sources/android/native_app_glue")
add_library(darkrecomp SHARED main_android.cpp frame_capture.cpp
    "${DARK_APP_GLUE}/android_native_app_glue.c"
    "${PROJECT_SOURCE_DIR}/app/windows/display_settings.cpp"
    "${PROJECT_SOURCE_DIR}/app/windows/keyboard_settings.cpp"
    "${PROJECT_SOURCE_DIR}/app/windows/mouse_settings.cpp"
    "${PROJECT_SOURCE_DIR}/runtime/native/application_poll.cpp"
    "${PROJECT_SOURCE_DIR}/runtime/native/light_flicker.cpp")
target_include_directories(darkrecomp PRIVATE "${DARK_APP_GLUE}")
target_link_libraries(darkrecomp PRIVATE DarkVulkan DarkRuntime android log z)
# NativeActivity resolves the entry named by android.app.func_name with dlsym;
# keep both it and the glue's default entry exported from the static link.
target_link_options(darkrecomp PRIVATE -Wl,-u,ANativeActivity_onCreate -Wl,-u,DarkActivity_onCreate
    -static-libstdc++ -Wl,--no-undefined)
