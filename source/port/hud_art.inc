enum { PVZ2_ICON_WIDTH=1382, PVZ2_ICON_HEIGHT=96, PVZ2_LEAF_SIZE=32,
       PVZ2_HUD_WIDTH=PVZ2_ICON_WIDTH+PVZ2_LEAF_SIZE };

static void pvz2_hud_add_art(uint32_t *atlas, const uint32_t *icons) {
    for (int y=0; y<PVZ2_ICON_HEIGHT; ++y)
        memcpy(atlas+y*PVZ2_HUD_WIDTH,icons+y*PVZ2_ICON_WIDTH,PVZ2_ICON_WIDTH*sizeof(*icons));

    for (int pressed=0; pressed<2; ++pressed) {
        for (int y=0; y<PVZ2_LEAF_SIZE; ++y) {
            for (int x=0; x<PVZ2_LEAF_SIZE; ++x) {
                const float t=(x+y-3.0f)/52.0f;
                const int distance=abs(x-y);
                const float d=distance-17.0f*sinf(3.141593f*t);
                uint32_t color=0;
                if (t>0 && t<1 && d<1.0f) {
                    const uint32_t alpha=(uint32_t)(255*fminf(1,1-d));
                    const uint32_t green=(uint32_t)(225-50*t);
                    const uint32_t red=(uint32_t)(pressed ? 255-20*t : 166-65*t);
                    const uint32_t fill=(pressed ? 51u : 42u)<<16 | green<<8 | red;
                    color=alpha<<24 | (d>-2.5f ? 0x152916 : distance<=1 ? 0x75f1da : fill);
                } else if (x>=25 && y>=25 && distance<=1 && x<=30 && y<=30) {
                    color=0xff306367;
                }
                atlas[(y+pressed*PVZ2_LEAF_SIZE)*PVZ2_HUD_WIDTH+PVZ2_ICON_WIDTH+x]=color;
            }
        }
    }
    atlas[64*PVZ2_HUD_WIDTH+PVZ2_ICON_WIDTH]=0xff1c2d15;
    atlas[64*PVZ2_HUD_WIDTH+PVZ2_ICON_WIDTH+1]=0xff75e6fc;
    atlas[64*PVZ2_HUD_WIDTH+PVZ2_ICON_WIDTH+2]=0xd085f1be;
}
