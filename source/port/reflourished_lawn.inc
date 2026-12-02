/* Private controller extension for the standalone port. The prepared image
 * digest pins these calls to the exact guest ABI. */
#include "pvz2_lawn.h"
#include <math.h>

enum {
    PVZ2_EXECUTABLE_END = 0x233fe0c,
    PVZ2_LAWN_APP = 0x2511918,
    PVZ2_LAYOUT_APP = 0x250f730,
    PVZ2_FIND_WIDGET = 0x5beb44,
    PVZ2_WIDGET_RECT = 0x5c1788,
    PVZ2_REGISTRY = 0x14ead90,
    PVZ2_RESOLVE_REF = 0x14f39cc,
    PVZ2_REF_IS_NULL = 0x14d926c,
    PVZ2_REF_TYPE = 0x14d9178,
    PVZ2_POOL = 0x14f31a4,
    PVZ2_POOL_ITEM = 0x14ede00,
    PVZ2_RELEASE_REF = 0x14d9154,
    PVZ2_RF_ZOMBIE_CURSOR_TABLE = 0x603f98,
};

typedef struct Pvz2LawnBridge {
    uintptr_t base, zombie_cursor_table, last_board, seed_packet, plant_packet;
    unsigned reports;
    int selected, seed_steps;
    Pvz2Point lawn_cursor, scan_cursor;
    uint64_t scan_us, hud_us, repeat_us, last_dpad;
    bool power_focus, collect_logged, layout_logged;
    Pvz2LawnGesture gesture;
    Pvz2Grid grid;
    Pvz2LawnHud hud;
} Pvz2LawnBridge;

typedef struct Pvz2LawnJob {
    Pvz2LawnBridge *bridge;
    Pvz2LawnAction action;
    Pvz2Point cursor, from, target;
    int seed_direction, seed_steps;
    uintptr_t check_packet;
    bool sweep, magnet, refresh_hud, confirm, report_pickup;
    bool playing, menu, target_found, acted;
    bool matching_cursor;
    unsigned collected;
} Pvz2LawnJob;

extern void pvz2_guest_indirect_result(uintptr_t function, uintptr_t first, uintptr_t second, void *out);

#include "lawn_image.inc"

static const Apk64Module *pvz2_lawn_prepared_module(const Apk64Linker *linker) {
    for (size_t i=0; i<apk64_linker_module_count(linker); ++i) {
        const Apk64Module *module=apk64_linker_module_at(linker,i);
        if (pvz2_lawn_image_matches(module)) return module;
    }
    return NULL;
}

static uintptr_t pvz2_lawn_zombie_cursor_table(const JavaLoadLibraryContext *context) {
    /* IZombieCursor shares PacketCursor's managed packet reference at +0x38. */
    static const uint8_t expected[] = {
        0x88,0x9b,0x23,0x84,0xfe,0xf2,0x1f,0xe4,0xca,0xf5,0xce,0xbc,0x54,0x34,0x19,0x10,
        0xe4,0xcc,0x0a,0x18,0x84,0xaf,0xbf,0xab,0xa6,0x47,0x3b,0xa3,0x87,0x82,0xa2,0xdb,
    };
    uintptr_t table=0;
    pthread_mutex_lock(&java_load_lock);
    for (size_t i=0; i<context->entry_count; ++i) {
        const JavaLibraryLoadEntry *entry=&context->entries[i];
        if (entry->state!=JAVA_LIBRARY_LOADED) continue;
        const Apk64Module *module=entry->module;
        if (!module->file_image || module->file_size!=6693552) continue;
        uint8_t hash[sizeof(expected)];
        sha256CalculateHash(hash,module->file_image,module->file_size);
        if (!memcmp(hash,expected,sizeof(expected))) {
            table=(uintptr_t)apk64_module_runtime_address(module,PVZ2_RF_ZOMBIE_CURSOR_TABLE);
            break;
        }
    }
    pthread_mutex_unlock(&java_load_lock);
    return table;
}

static bool pvz2_lawn_read(uintptr_t address, void *out, size_t size) {
    MemoryInfo info;
    u32 page;
    if (!address || R_FAILED(svcQueryMemory(&info,&page,address)) || !(info.perm&Perm_R) ||
        info.type==MemType_Io || address<info.addr || address-info.addr>=info.size ||
        size>info.size-(address-info.addr)) return false;
    memcpy(out,(const void *)address,size);
    return true;
}

static uintptr_t pvz2_lawn_ptr(uintptr_t address) {
    uintptr_t pointer=0;
    (void)pvz2_lawn_read(address,&pointer,sizeof(pointer));
    return pointer;
}

static uintptr_t pvz2_lawn_call(uintptr_t function, uintptr_t first, uintptr_t second) {
    return ((uintptr_t (*)(uintptr_t,uintptr_t))function)(first,second);
}

static uintptr_t pvz2_lawn_pool_item(uintptr_t base, uintptr_t registry, uintptr_t reference) {
    if (!registry || !pvz2_lawn_ptr(reference)) return 0;
    uintptr_t resolved=0;
    pvz2_guest_indirect_result(base+PVZ2_RESOLVE_REF,registry,reference,&resolved);
    uintptr_t object=0;
    if (!pvz2_lawn_call(base+PVZ2_REF_IS_NULL,(uintptr_t)&resolved,0)) {
        const uintptr_t type=pvz2_lawn_call(base+PVZ2_REF_TYPE,(uintptr_t)&resolved,0);
        const uintptr_t pool=pvz2_lawn_call(base+PVZ2_POOL,registry,type);
        if (pool) object=pvz2_lawn_call(base+PVZ2_POOL_ITEM,pool,(uintptr_t)&resolved);
    }
    (void)pvz2_lawn_call(base+PVZ2_RELEASE_REF,(uintptr_t)&resolved,0);
    return object;
}

static uintptr_t pvz2_lawn_widget(uintptr_t base, const char *name) {
    /* The guest libc++ string short representation has a 22-byte capacity. */
    unsigned char string[24]={0};
    size_t n=strlen(name);
    if (n>22 || !pvz2_lawn_ptr(base+0x256a0d8)) return 0;
    string[0]=(unsigned char)(n*2);
    memcpy(string+1,name,n);
    return pvz2_lawn_call(base+PVZ2_FIND_WIDGET,(uintptr_t)string,0);
}

static bool pvz2_lawn_shown(uintptr_t base, uintptr_t widget) {
    uintptr_t table=pvz2_lawn_ptr(widget);
    if (table<base+0x2350180 || table>=base+0x2507880) return false;
    uintptr_t visible=pvz2_lawn_ptr(table+0xa8);
    return visible>=base && visible-base<PVZ2_EXECUTABLE_END && pvz2_lawn_call(visible,widget,0)!=0;
}

static bool pvz2_lawn_widget_bounds(uintptr_t base, uintptr_t widget, int32_t rect[4]) {
    if (!pvz2_lawn_shown(base,widget)) return false;
    uintptr_t registry=pvz2_lawn_call(base+PVZ2_REGISTRY,0,0);
    /* The guest rectangle getter assumes the layout object exists. */
    uintptr_t layout=pvz2_lawn_pool_item(base,registry,widget+0x50);
    int32_t layout_end;
    const bool anchored=layout && pvz2_lawn_read(layout+0xf0,&layout_end,sizeof(layout_end));
    pvz2_guest_indirect_result(base+(anchored ? PVZ2_WIDGET_RECT : 0x5bd458),widget,0,rect);
    return true;
}

static bool pvz2_lawn_widget_target(uintptr_t base, uintptr_t widget, float scale, Pvz2Point *out) {
    _Alignas(16) int32_t rect[4]={0};
    return pvz2_lawn_widget_bounds(base,widget,rect) && pvz2_lawn_target(rect,scale,out);
}

static uintptr_t pvz2_lawn_seed_packet(uintptr_t base, uintptr_t bank, uintptr_t registry, int index) {
    uintptr_t ref=0;
    pvz2_guest_indirect_result(base+0x12d2374,bank,(uintptr_t)&index,&ref);
    const uintptr_t packet=pvz2_lawn_pool_item(base,registry,(uintptr_t)&ref);
    (void)pvz2_lawn_call(base+PVZ2_RELEASE_REF,(uintptr_t)&ref,0);
    return packet;
}

static void pvz2_lawn_seed_focus(Pvz2LawnJob *job, uintptr_t board, float scale) {
    const uintptr_t base=job->bridge->base;
    job->bridge->hud.seed=(Pvz2Rect){0};
    job->bridge->seed_packet=0;
    job->bridge->hud.visible&=~((1u<<PVZ2_BADGE_L)|(1u<<PVZ2_BADGE_R));
    if (!pvz2_lawn_ptr(board+0x3e0)) return;
    const uintptr_t bank=pvz2_lawn_call(base+0xaa1be8,board,0);
    int8_t count=0;
    if (!bank || !pvz2_lawn_read(bank+0x1f8,&count,sizeof(count)) || count<1 || count>PVZ2_MAX_SEEDS) return;
    const uintptr_t registry=pvz2_lawn_call(base+PVZ2_REGISTRY,0,0);
    int index=job->bridge->selected;
    uintptr_t packet=index>=0 && index<count && !job->seed_steps ?
        pvz2_lawn_seed_packet(base,bank,registry,index) : 0;
    if (!pvz2_lawn_shown(base,packet)) {
        unsigned present=0;
        uintptr_t packets[PVZ2_MAX_SEEDS]={0};
        for (int i=0; i<count; ++i) {
            packets[i]=pvz2_lawn_seed_packet(base,bank,registry,i);
            if (pvz2_lawn_shown(base,packets[i])) present|=1u<<i;
        }
        index=pvz2_lawn_focus_seed(index,count,present,job->seed_steps);
        job->bridge->selected=index;
        if (index>=0) {
            job->acted=job->seed_steps!=0;
            packet=packets[index];
        }
    }
    _Alignas(16) int32_t rect[4]={0};
    Pvz2Rect bounds;
    if (pvz2_lawn_widget_bounds(base,packet,rect) && pvz2_lawn_rect(rect,scale,&bounds)) {
        job->bridge->hud.seed=bounds;
        job->bridge->seed_packet=packet;
        const float x=bounds.x+bounds.w+16;
        job->bridge->hud.badges[PVZ2_BADGE_L]=(Pvz2Point){x,bounds.y+bounds.h*0.5f-10};
        job->bridge->hud.badges[PVZ2_BADGE_R]=(Pvz2Point){x,bounds.y+bounds.h*0.5f+10};
        job->bridge->hud.visible|=(1u<<PVZ2_BADGE_L)|(1u<<PVZ2_BADGE_R);
    }
}

static bool pvz2_lawn_cursor_matches(const Pvz2LawnBridge *bridge, uintptr_t cursor, uintptr_t packet) {
    const uintptr_t base=bridge->base;
    if (!packet || !cursor) return false;
    const uintptr_t table=pvz2_lawn_ptr(cursor);
    if (!table || (table!=base+0x2491a60 && table!=bridge->zombie_cursor_table)) return false;
    const uintptr_t registry=pvz2_lawn_call(base+PVZ2_REGISTRY,0,0);
    return pvz2_lawn_pool_item(base,registry,cursor+0x38)==packet;
}

static void pvz2_lawn_refresh_hud(Pvz2LawnJob *job, uintptr_t board, const int32_t size[2],
                                  float grid_scale, float ui_scale) {
    int32_t position[2], cells[2];
    float camera[3];
    Pvz2LawnBridge *bridge=job->bridge;
    bridge->grid=(Pvz2Grid){0};
    if (pvz2_lawn_read(board+0x44,position,sizeof(position)) &&
        pvz2_lawn_read(board+0xd8,cells,sizeof(cells)) && pvz2_lawn_read(board+0x460,camera,sizeof(camera))) {
        const Pvz2GridAxis x={size[0],position[0],grid_scale,camera[0],camera[1]};
        const Pvz2GridAxis y={size[1],position[1],grid_scale,camera[0],camera[2]};
        (void)pvz2_lawn_grid(&bridge->grid,x,y,cells[0],cells[1]);
    }
    bridge->hud.visible=0;
    static const struct { Pvz2Badge icon; const char *widget; } badges[]={
        {PVZ2_BADGE_B,"UIShovel"}, {PVZ2_BADGE_X,"UIPlantfood"},
        {PVZ2_BADGE_Y,"UIFastForwardButton"}, {PVZ2_BADGE_ZL,"UIPowerupHolder"},
        {PVZ2_BADGE_PLUS,"UIPauseButton"},
    };
    for (size_t i=0; i<sizeof(badges)/sizeof(badges[0]); ++i) {
        _Alignas(16) int32_t rect[4]={0};
        Pvz2Rect bounds;
        const Pvz2Badge badge=badges[i].icon;
        if (!pvz2_lawn_widget_bounds(bridge->base,pvz2_lawn_widget(bridge->base,badges[i].widget),rect) ||
            !pvz2_lawn_rect(rect,ui_scale,&bounds)) continue;
        bridge->hud.badges[badge]=(Pvz2Point){bounds.x+bounds.w-6,bounds.y+7};
        bridge->hud.visible|=1u<<badge;
    }
}

static unsigned pvz2_lawn_collect(const Pvz2LawnJob *job) {
    const uintptr_t base=job->bridge->base;
    const uintptr_t registry=pvz2_lawn_call(base+PVZ2_REGISTRY,0,0);
    if (!registry || !pvz2_lawn_call(base+PVZ2_POOL,registry,0x48)) return 0;
    _Alignas(16) uintptr_t iterator[4]={0};
    pvz2_guest_indirect_result(base+0x11beef0,0,0x48,iterator);
    unsigned collected=0;
    int32_t event[14]={0};
    const float dx=job->cursor.x-job->from.x, dy=job->cursor.y-job->from.y;
    const int steps=(int)fminf(12.0f, fmaxf(1.0f,ceilf(hypotf(dx,dy)/20.0f)));
    for (int i=0; i<4096 && pvz2_lawn_call(base+0x14ea3cc,(uintptr_t)iterator,0); ++i) {
        uintptr_t ref=0;
        pvz2_guest_indirect_result(base+0x14ea364,(uintptr_t)iterator,0,&ref);
        const uintptr_t item=pvz2_lawn_pool_item(base,registry,(uintptr_t)&ref);
        (void)pvz2_lawn_call(base+PVZ2_RELEASE_REF,(uintptr_t)&ref,0);
        const uintptr_t type=pvz2_lawn_ptr(item);
        const bool sun=type==base+0x2395208;
        const bool eligible=sun || (job->magnet && type==base+0x23bb9b8);
        uint32_t flags=0, state=0;
        if (eligible && pvz2_lawn_read(item+0x88,&flags,sizeof(flags)) && !(flags&0xd0) &&
            pvz2_lawn_read(item+0x90,&state,sizeof(state)) && state!=1) {
            /* The hit test reads the Android pointer position at +0x10/+0x14. */
            bool hit=job->magnet;
            for (int sample=0; !hit && sample<=steps; ++sample) {
                event[4]=(int32_t)(job->from.x+dx*sample/steps);
                event[5]=(int32_t)(job->from.y+dy*sample/steps);
                hit=pvz2_lawn_call(base+0x64f86c,item,(uintptr_t)event)!=0;
            }
            if (hit) {
                (void)pvz2_lawn_call(base+0x64f998,item,0);
                ++collected;
            }
        }
        (void)pvz2_lawn_call(base+0x14ea3b0,(uintptr_t)iterator,0);
    }
    (void)pvz2_lawn_call(base+0x14ea1fc,(uintptr_t)iterator,0);
    return collected;
}

static void pvz2_lawn_job(void *opaque) {
    Pvz2LawnJob *job=opaque;
    const uintptr_t base=job->bridge->base;
    const uintptr_t app=pvz2_lawn_ptr(pvz2_lawn_ptr(base+PVZ2_LAWN_APP));
    const uintptr_t layout_app=pvz2_lawn_ptr(pvz2_lawn_ptr(base+PVZ2_LAYOUT_APP));
    int32_t size[2];
    float grid_scale=0;
    if (!app || !layout_app || !apk64_bionic_tls_validate_current() ||
        !pvz2_lawn_read(app+0xf4,size,sizeof(size)) || size[0]<1 ||
        !pvz2_lawn_read(layout_app+0x980,&grid_scale,sizeof(grid_scale)) ||
        !isfinite(grid_scale) || grid_scale<=0 || grid_scale>4) return;
    /* Anchored widget bounds are already in the app's UI coordinates. */
    const float ui_scale=pvz2_lawn_ui_scale(size[1]);
    if (!ui_scale) return;
    const uintptr_t board=pvz2_lawn_ptr(app+0x9a8);
    if (job->bridge->last_board!=board) {
        job->bridge->last_board=board;
        job->bridge->selected=-1;
        job->bridge->power_focus=false;
        job->bridge->layout_logged=false;
        job->bridge->grid=(Pvz2Grid){0};
        job->bridge->hud=(Pvz2LawnHud){0};
        job->refresh_hud=true;
        job->from=job->cursor;
    }
    const uintptr_t manager=board ? pvz2_lawn_ptr(board+0x20) : 0;
    const uintptr_t modal=manager ? pvz2_lawn_ptr(manager+0xe0) : 0;
    const uintptr_t pause=board ? pvz2_lawn_ptr(board+0x6c8) : 0;
    int32_t state=-1;
    if (board) (void)pvz2_lawn_read(board+0xe0,&state,sizeof(state));
    uintptr_t pause_reason=0;
    const bool pause_known=pause && pvz2_lawn_read(pause+24,&pause_reason,sizeof(pause_reason));
    job->playing=board && manager && state==5 && !modal && pause_known && !pause_reason;
    job->menu=(!board || (state==3 && !modal));

    if (job->check_packet) {
        uintptr_t active[2]={0};
        const bool valid=job->playing && pvz2_lawn_read(board+0x3f0,active,sizeof(active)) &&
            active[1]>=active[0] && active[1]-active[0]<=16*sizeof(uintptr_t) &&
            (active[1]-active[0])%sizeof(uintptr_t)==0;
        const size_t count=valid ? (active[1]-active[0])/sizeof(uintptr_t) : 0;
        uintptr_t first_table=0;
        for (size_t i=0; i<count; ++i) {
            const uintptr_t cursor=pvz2_lawn_ptr(active[0]+i*sizeof(uintptr_t));
            if (i==0 && job->report_pickup) first_table=pvz2_lawn_ptr(cursor);
            if (pvz2_lawn_cursor_matches(job->bridge,cursor,job->check_packet)) {
                job->matching_cursor=true;
                break;
            }
        }
        if (job->report_pickup) {
            const uintptr_t pending=job->playing ? pvz2_lawn_ptr(board+0x408) : 0;
            APK64_LOGCI("DIAG","pvz2 pickup state slot=%d playing=%d activeValid=%d activeCount=%zu firstTable=%p pendingTable=%p packetTable=%p match=%d",
                job->bridge->selected,job->playing,valid,count,(void *)first_table,
                (void *)pvz2_lawn_ptr(pending),(void *)pvz2_lawn_ptr(job->check_packet),job->matching_cursor);
        }
        return;
    }

    if (job->playing) {
        const bool report_layout=job->refresh_hud && !job->bridge->layout_logged;
        if (report_layout) APK64_LOGCI("DIAG","pvz2 hud layout phase=begin");
        if (job->refresh_hud) pvz2_lawn_refresh_hud(job,board,size,grid_scale,ui_scale);
        if (job->refresh_hud || job->seed_steps || job->confirm) pvz2_lawn_seed_focus(job,board,ui_scale);
        if (report_layout) {
            const Pvz2Rect seed=job->bridge->hud.seed;
            APK64_LOGCI("DIAG","pvz2 hud layout phase=end app=%dx%d uiScale=%.4f gridScale=%.4f columns=%d rows=%d badges=0x%x slot=%d seed=%d,%d,%d,%d",
                size[0],size[1],ui_scale,grid_scale,job->bridge->grid.columns,job->bridge->grid.rows,job->bridge->hud.visible,
                job->bridge->selected,seed.x,seed.y,seed.w,seed.h);
            job->bridge->layout_logged=true;
        }
        if (job->confirm || job->seed_steps)
            job->matching_cursor=pvz2_lawn_cursor_matches(job->bridge,pvz2_lawn_ptr(board+0x408),job->bridge->seed_packet);
    } else {
        job->bridge->grid=(Pvz2Grid){0};
        job->bridge->hud=(Pvz2LawnHud){0};
    }

    if (job->playing && (job->sweep || job->magnet)) {
        const bool first=!job->bridge->collect_logged;
        if (first) APK64_LOGCI("DIAG","pvz2 lawn collect phase=begin sweep=%d magnet=%d",job->sweep,job->magnet);
        job->collected=pvz2_lawn_collect(job);
        if (first) APK64_LOGCI("DIAG","pvz2 lawn collect phase=end requested=%u",job->collected);
        job->bridge->collect_logged=true;
    }
    if (job->action==PVZ2_LAWN_NONE) return;
    if (job->action==PVZ2_LAWN_PRIMARY && !job->playing) {
        if (modal && pvz2_lawn_ptr(modal)==base+0x24bcf00) {
            int32_t rect[4];
            if (pvz2_lawn_read(modal+0x44,rect,sizeof(rect)) && rect[2]>0 && rect[3]>0 &&
                rect[2]<4096 && rect[3]<4096) {
                /* PauseDialog's Resume button is right-aligned on the bottom row. */
                const int32_t resume[4]={rect[0]+(int32_t)(rect[2]*0.82f),
                                         rect[1]+(int32_t)(rect[3]*0.904f),1,1};
                job->target_found=pvz2_lawn_target(resume,ui_scale,&job->target);
            }
        } else if (state==3 && !modal && pvz2_lawn_shown(base,pvz2_lawn_widget(base,"UISeedChooser"))) {
            job->target_found=pvz2_lawn_widget_target(base,pvz2_lawn_widget(base,"UIStartGameButton"),ui_scale,&job->target);
        }
        return;
    }
    if (!job->playing) return;

    if (job->action==PVZ2_LAWN_SEED) return;
    if (job->action==PVZ2_LAWN_SPEED) {
        const uintptr_t widget=pvz2_lawn_widget(base,"UIFastForwardButton");
        if (pvz2_lawn_ptr(widget)==base+0x24b2dc0 && pvz2_lawn_shown(base,widget)) {
            (void)pvz2_lawn_call(base+0x12300ec,widget,0);
            job->acted=true;
        }
        return;
    }
    const char *widget_name=job->action==PVZ2_LAWN_SHOVEL ? "UIShovel" :
        job->action==PVZ2_LAWN_FOOD ? "UIPlantfood" :
        job->action==PVZ2_LAWN_POWER ? "UIPowerup" : "UIPauseButton";
    if (job->action==PVZ2_LAWN_POWER && !pvz2_lawn_shown(base,pvz2_lawn_widget(base,"UIPowerupHolder"))) return;
    job->target_found=pvz2_lawn_widget_target(base,pvz2_lawn_widget(base,widget_name),ui_scale,&job->target);
}

static Pvz2Point pvz2_lawn_dpad(Pvz2LawnBridge *bridge, Apk64InputSnapshot *input, uint64_t now) {
    Pvz2Controls *controls=&g_pvz2_controls;
    Pvz2Point cursor={controls->x,controls->y};
    const uint64_t directions=controls->dpad|controls->dpad_down;
    controls->grid_dpad=bridge->grid.columns!=0 && !bridge->power_focus;
    if (controls->grid_dpad && directions &&
        (directions!=bridge->last_dpad || controls->dpad_down || now>=bridge->repeat_us)) {
        const int dx=!!(directions&APK64_BTN_DRIGHT)-!!(directions&APK64_BTN_DLEFT);
        const int dy=!!(directions&APK64_BTN_DDOWN)-!!(directions&APK64_BTN_DUP);
        Pvz2Rect tile;
        if ((dx || dy) && pvz2_lawn_tile(&bridge->grid,cursor,dx,dy,&tile)) {
            cursor=(Pvz2Point){tile.x+tile.w*0.5f,tile.y+tile.h*0.5f};
            pvz2_controls_move(controls,cursor.x,cursor.y,input);
        }
        bridge->repeat_us=now+(directions==bridge->last_dpad && !controls->dpad_down ? 105000 : 245000);
    }
    bridge->last_dpad=directions;
    bridge->hud.tile=(Pvz2Rect){0};
    if (controls->grid_dpad) (void)pvz2_lawn_tile(&bridge->grid,cursor,0,0,&bridge->hud.tile);
    return cursor;
}

static void pvz2_lawn_frame(Pvz2LawnBridge *bridge, Apk64InputSnapshot *input,
                            const Apk64DisplayPlan *plan) {
    const bool physical=input->touch_count && !g_pvz2_controls.pressed;
    const bool allowed=bridge->base && input->controller_connected &&
        plan->aspect==APK64_DISPLAY_LANDSCAPE && !plan->reverse &&
        plan->logical_width==PVZ2_POINTER_WIDTH && plan->logical_height==PVZ2_POINTER_HEIGHT &&
        appletGetFocusState()==AppletFocusState_InFocus && !apk64_android_port_sheet_active() && !physical;
    if (!allowed || g_pvz2_controls.right_pointer) {
        if (bridge->gesture.active) {
            if (!g_pvz2_controls.controller_mode)
                APK64_LOGCI("DIAG","pvz2 lawn gesture phase=cancel reason=touch-mode");
            apk64_android_cancel_touches(apk64_android_activity());
            bridge->gesture.active=false;
            bridge->plant_packet=0;
        }
        if (g_pvz2_controls.grid_dpad || bridge->hud_us) {
            pvz2_lawn_hud_publish(&(Pvz2LawnHud){0});
            bridge->hud_us=0;
        }
        g_pvz2_controls.grid_dpad=false;
        bridge->power_focus=false;
        bridge->seed_steps=0;
        bridge->last_dpad=0;
        bridge->scan_us=0;
        return;
    }
    const Pvz2Pointer pointer=pvz2_pointer_snapshot();
    const uint64_t now=fast_tick_us();
    bridge->seed_steps=pvz2_lawn_seed_steps(bridge->seed_steps,input->buttons_down);
    if (bridge->gesture.active) {
        input->buttons_down&=~APK64_BTN_B;
        if (bridge->plant_packet) {
            const bool drag=bridge->gesture.moves!=0;
            Pvz2LawnJob check={.bridge=bridge,.check_packet=bridge->plant_packet,.report_pickup=bridge->reports<64u};
            const bool completed=java_gl_call(pvz2_lawn_job,&check);
            const bool accepted=completed && check.matching_cursor;
            if (!accepted) bridge->gesture.moves=0;
            if (bridge->reports<64u)
                APK64_LOGCI("DIAG","pvz2 seed pickup slot=%d mode=%s outcome=%s",bridge->selected,
                    drag ? "plant" : "select",accepted ? "accepted" : completed ? "unavailable" : "renderer-unavailable");
            bridge->plant_packet=0;
        }
        const Pvz2Point cursor=pvz2_lawn_dpad(bridge,input,now);
        pvz2_lawn_gesture_step(&bridge->gesture,input,cursor);
        pvz2_lawn_hud_publish(&bridge->hud);
        return;
    }
    if (apk64_jni_process_exit_requested(NULL,0)) return;

    const uint64_t down=input->buttons_down;
    Pvz2LawnAction action=pointer.pressed ? PVZ2_LAWN_NONE : pvz2_lawn_action(input);
    if (action==PVZ2_LAWN_NONE && bridge->seed_steps && !pointer.pressed) action=PVZ2_LAWN_SEED;
    const bool confirm=g_pvz2_controls.confirm_down;
    const bool refresh=!bridge->hud_us || now-bridge->hud_us>=UINT64_C(250000);
    Pvz2Point cursor={g_pvz2_controls.x,g_pvz2_controls.y};
    const bool scan_due=now-bridge->scan_us>=UINT64_C(65000);
    const bool magnet=scan_due && (input->buttons&APK64_BTN_ZR);
    const bool sweep=scan_due && bridge->scan_us && (bridge->scan_cursor.x!=cursor.x || bridge->scan_cursor.y!=cursor.y);
    if (action==PVZ2_LAWN_NONE && !magnet && !sweep && !refresh && !confirm) {
        (void)pvz2_lawn_dpad(bridge,input,now);
        pvz2_lawn_hud_publish(&bridge->hud);
        return;
    }

    Pvz2LawnJob job={.bridge=bridge,.action=action,.cursor=cursor,.from=bridge->scan_us ? bridge->scan_cursor : cursor,
        .seed_direction=bridge->seed_steps>0 || (down&APK64_BTN_R) ? 1 : -1,
        .seed_steps=action==PVZ2_LAWN_SEED ? bridge->seed_steps : 0,
        .magnet=magnet,.sweep=sweep,.refresh_hud=refresh,.confirm=confirm};
    if (action==PVZ2_LAWN_SEED) bridge->seed_steps=0;
    if (refresh) bridge->hud_us=now;
    if (scan_due) {
        bridge->scan_cursor=cursor;
        bridge->scan_us=now;
    }
    const bool report=(action!=PVZ2_LAWN_NONE || confirm || (down&APK64_BTN_ZR)) && bridge->reports++<64u;
    static const char *const names[]={"collect","shovel","plant-food","seed-or-page","pause-or-start","fast-forward","power-ups"};
    if (report) APK64_LOGCI("DIAG","pvz2 lawn phase=dispatch action=%s magnet=%d",names[action],magnet);
    if (!java_gl_call(pvz2_lawn_job,&job)) {
        APK64_LOGCW("DIAG","pvz2 lawn outcome=renderer-unavailable action=%s",names[action]);
        bridge->base=0;
        g_pvz2_controls.grid_dpad=false;
        pvz2_lawn_hud_publish(&(Pvz2LawnHud){0});
        return;
    }
    if (report) APK64_LOGCI("DIAG","pvz2 lawn outcome=%s action=%s playing=%d menu=%d target=%.1f,%.1f collectRequests=%u",
        job.target_found ? "target" : job.acted ? "invoked" : "no-target",names[action],
        job.playing,job.menu,job.target.x,job.target.y,job.collected);

    if (!job.playing) {
        bridge->power_focus=false;
        bridge->grid=(Pvz2Grid){0};
        bridge->hud=(Pvz2LawnHud){0};
    }
    cursor=pvz2_lawn_dpad(bridge,input,now);
    pvz2_lawn_hud_publish(&bridge->hud);
    const Pvz2Rect seed=bridge->hud.seed;
    if (report && action==PVZ2_LAWN_SEED && job.playing)
        APK64_LOGCI("DIAG","pvz2 seed focus slot=%d steps=%d rect=%d,%d,%d,%d pendingMatch=%d",
            bridge->selected,job.seed_steps,seed.x,seed.y,seed.w,seed.h,job.matching_cursor);
    if (report && job.playing && confirm && job.matching_cursor)
        APK64_LOGCI("DIAG","pvz2 seed place slot=%d mode=pending touch=%.1f,%.1f",bridge->selected,cursor.x,cursor.y);
    if (job.playing && confirm && !job.matching_cursor && bridge->seed_packet && bridge->hud.tile.w>0) {
        g_pvz2_controls.suppress_click=true;
        if (pvz2_lawn_pick(&bridge->gesture,input,seed,&bridge->hud.tile)) {
            bridge->plant_packet=bridge->seed_packet;
            if (report) APK64_LOGCI("DIAG","pvz2 seed plant slot=%d pickup=%.1f,%.1f tile=%d,%d",
                bridge->selected,input->touches[0].x,input->touches[0].y,bridge->hud.tile.x,bridge->hud.tile.y);
        } else {
            input->touch_count=0;
        }
        return;
    }
    if (job.playing) input->buttons_down&=~APK64_BTN_B;
    if (action==PVZ2_LAWN_SEED && job.playing && bridge->seed_packet && !job.matching_cursor &&
        pvz2_lawn_pick(&bridge->gesture,input,seed,NULL)) {
        bridge->plant_packet=bridge->seed_packet;
        if (report) APK64_LOGCI("DIAG","pvz2 seed tap slot=%d pickup=%.1f,%.1f",
            bridge->selected,input->touches[0].x,input->touches[0].y);
    } else if (action==PVZ2_LAWN_SEED && job.menu) {
        const float start=cursor.x<320 ? 320 : cursor.x>960 ? 960 : cursor.x;
        pvz2_lawn_gesture_start(&bridge->gesture,input,(Pvz2Point){start,cursor.y},
            (Pvz2Point){start-job.seed_direction*270,cursor.y},2,0);
    } else if (job.target_found && action==PVZ2_LAWN_POWER) {
        if (!bridge->power_focus) bridge->lawn_cursor=cursor;
        const Pvz2Point target=bridge->power_focus ? bridge->lawn_cursor : job.target;
        bridge->power_focus=!bridge->power_focus;
        g_pvz2_controls.x=target.x;
        g_pvz2_controls.y=target.y;
    } else if (job.target_found) {
        const uint64_t hold=action==PVZ2_LAWN_SHOVEL ? APK64_BTN_B : action==PVZ2_LAWN_FOOD ? APK64_BTN_X : 0;
        pvz2_lawn_gesture_start(&bridge->gesture,input,job.target,job.target,0,hold);
    }
}
