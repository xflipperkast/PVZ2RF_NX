#include "apk_scan.inc"

#define PORT_VERSION "1.2.1"
#define PORT_STAMP __DATE__ " " __TIME__

static size_t pvz2_choose_apk(const Pvz2ApkList *list) {
    if (list->count<=1) return list->count ? 0 : SIZE_MAX;
    if (!apk64_input_init()) return SIZE_MAX;
    const size_t page_size=64;
    size_t page=0, selection=SIZE_MAX;
    Apk64InputSnapshot input={0};
    apk64_input_update(&input);
    while (appletMainLoop()) {
        Apk64DialogItem items[66];
        const size_t available=list->count-page;
        const size_t shown=available<page_size ? available : page_size;
        size_t count=0;
        if (page) items[count++]=(Apk64DialogItem){.text="Previous page",.actionable=true,.enabled=true};
        for (size_t i=0; i<shown; ++i)
            items[count++]=(Apk64DialogItem){.text=list->names[page+i],.actionable=true,.enabled=true};
        if (available>shown)
            items[count++]=(Apk64DialogItem){.text="Next page",.actionable=true,.enabled=true};
        const Apk64DialogSheet sheet={.identity=list,.title="Choose an APK",.items=items,.count=count};
        apk64_input_update(&input);
        const int action=apk64_dialog_present_native(&sheet,&input);
        if (action < -1) break;
        if (action>=0) {
            if (!action && page) page-=page_size;
            else if ((size_t)action==shown+(page!=0) && available>shown) page+=page_size;
            else {
                selection=page+(size_t)action-(page!=0);
                break;
            }
            apk64_dialog_close();
        }
        svcSleepThread(16000000);
    }
    apk64_dialog_close();
    apk64_input_shutdown();
    return selection;
}

int main(int argc, char **argv) {
    if (apk64_file_pin_init_writeback) (void)apk64_file_pin_init_writeback();
    if (apk64_heap_cache_enable) apk64_heap_cache_enable();
    (void)mkdir(PORT_ROOT,0777);
    const Apk64LogLevel level = apk64_diag_read_log_level(PORT_ROOT "/config.ini",NULL);
    const Apk64PerfMode mode = level == APK64_LOG_LEVEL_FULL ? APK64_PERF_DEEP :
                               level == APK64_LOG_LEVEL_MEDIUM ? APK64_PERF_LIGHT : APK64_PERF_OFF;
    apk64_diag_set_log_level(level);
    (void)apk64_profile_configure(PORT_ROOT "/config.ini",mode);
    (void)apk64_diag_init_session(PORT_ROOT "/logs","pvz2_rf_nx " PORT_VERSION " built=" PORT_STAMP);
    apk64_diag_set_stdout(false);
    APK64_LOGCI("RUNTIME","pvz2_rf_nx " PORT_VERSION " built=" PORT_STAMP " level=%s",apk64_diag_log_level_name(level));
    extern char _start[];
    APK64_LOGCI("RUNTIME","host-text-base address=%p",(void *)_start);
    apk64_compat_set_retain_discarded_memory(true);
    char folder[768]=PORT_ROOT;
    if (argc>0 && argv && argv[0] && (!strncmp(argv[0],"sdmc:/",6) || argv[0][0]=='/')) {
        const char *slash=strrchr(argv[0],'/');
        const size_t length=(size_t)(slash-argv[0]);
        const char *device=argv[0][0]=='/' ? "sdmc:" : "";
        if (length+strlen(device)<sizeof(folder))
            snprintf(folder,sizeof(folder),"%s%.*s",device,(int)length,argv[0]);
    }
    const Result romfs=romfsInit();
    Pvz2ApkList list={0};
    bool pass = false;
    if (R_FAILED(romfs)) {
        APK64_LOGCE("RUNTIME","embedded port assets unavailable result=0x%x",romfs);
        (void)pvz2_splash("The NRO is missing its embedded resources.");
    } else if (!pvz2_apk_scan(folder,&list) || !list.count) {
        APK64_LOGCE("PACKAGE","no APK selectable in folder=%s",folder);
        (void)pvz2_splash("Put an APK next to the NRO.");
    } else if (pvz2_splash(NULL)) {
        const size_t index=pvz2_choose_apk(&list);
        if (index<list.count) {
            char apk_path[1024];
            const int length=snprintf(apk_path,sizeof(apk_path),"%s/%s",folder,list.names[index]);
            if (length>=0 && (size_t)length<sizeof(apk_path)) {
                APK64_LOGCI("RUNTIME","APK selected path=%s candidates=%zu",apk_path,list.count);
                apk64_dex_profiler_start();
                pass=run_stage14_game_launch(apk_path,NULL);
            }
        }
    }
    pvz2_apk_list_free(&list);
    apk64_dex_profiler_shutdown();
    apk64_compat_network_shutdown();
    pvz2_ui_close();
    if (R_SUCCEEDED(romfs)) romfsExit();
    APK64_LOGT("pvz2_rf_nx: %s",pass?"PASS":"FAIL");
    apk64_diag_shutdown();
    return pass?0:1;
}
