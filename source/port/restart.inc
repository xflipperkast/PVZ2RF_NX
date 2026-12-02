static void pvz2_finish_update(bool idle, bool saved) {
    const char *reason = !saved ? "storage" : !idle ? "workers-live" : "loader-unavailable";
    if (saved && idle && envHasNextLoad()) {
        const char path[] = PORT_ROOT "/pvz2_rf_nx.nro";
        struct stat file;
        if (stat(path, &file) == 0 && S_ISREG(file.st_mode)) {
            const Result rc = envSetNextLoad(path, path);
            APK64_LOGCI("DIAG", "pvz2 update restart outcome=%s path=%s rc=0x%x",
                        R_SUCCEEDED(rc) ? "queued" : "loader-rejected", path, rc);
            if (R_SUCCEEDED(rc)) return;
            reason = "loader-rejected";
        } else {
            reason = "installed-nro-missing";
        }
    }

    const Apk64DialogItem items[] = {
        {.text = saved ? "Reopen PvZ2 Reflourished from the Homebrew Menu to finish the update."
                       : "The SD card could not confirm the update writes. Reopen the game and check the update status."},
        {.text = "Close game", .actionable = true, .enabled = true},
    };
    const Apk64DialogSheet sheet = {.identity = items, .title = saved ? "Restart required" : "Update storage error",
                                  .items = items, .count = sizeof(items) / sizeof(items[0])};
    Apk64InputSnapshot input = {0};
    int action = apk64_dialog_present_native(&sheet, &input);
    APK64_LOGCI("DIAG", "pvz2 update restart outcome=manual-reopen reason=%s saved=%d prompt=%d",
                reason, saved, action != -3);
    apk64_diag_flush();
    if (action == -1 && apk64_input_init()) {
        apk64_input_update(&input);
        uint64_t armed = ~(input.buttons & (APK64_BTN_A | APK64_BTN_B | APK64_BTN_ZR));
        bool had_touch = false;
        while (action == -1 && appletMainLoop()) {
            apk64_input_update(&input);
            if (input.buttons_down & armed & (APK64_BTN_A | APK64_BTN_B | APK64_BTN_ZR)) break;
            armed |= input.buttons_up;
            if (input.touch_count || had_touch) action = apk64_dialog_present_native(&sheet, &input);
            had_touch = input.touch_count != 0;
            svcSleepThread(16000000);
        }
        apk64_input_shutdown();
    }
    apk64_dialog_close();
}
