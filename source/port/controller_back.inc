static bool pvz2_dispatch_back(const Apk64InputSnapshot *input) {
    if (!(input->buttons_down & APK64_BTN_B) || apk64_android_port_sheet_active() ||
        apk64_android_activity_state() != APK64_ANDROID_ACTIVITY_RESUMED) return true;
    void *activity = apk64_android_activity();
    void *env = apk64_jni_current_env();
    if (!activity || !env) return true;
    APK64_LOGCI("DIAG", "pvz2 controller action=back phase=dispatch");
    Apk64JniValue ignored = {0};
    const bool ok = apk64_android_call_virtual(env, activity, "onBackPressed", "()V", NULL, 0, &ignored);
    const bool failed = !ok && apk64_jni_exception_pending_host(env);
    apk64_log_category("DIAG", failed ? "WARN" : "INFO",
                       "pvz2 controller action=back outcome=%s",
                       ok ? "delivered" : failed ? "exception" : "unhandled");
    return !failed;
}
