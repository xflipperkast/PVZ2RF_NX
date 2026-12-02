#include "pvz2_lawn.h"
#include "apk64/apk.h"
#include <math.h>
#include "hud_art.inc"

static _Thread_local struct {
    EGLContext context;
    GLuint program, texture, vbo, vao;
    GLint sampler;
    bool failed, logged;
} g_pvz2_hud_gl;

static void pvz2_hud_gl_forget(EGLContext context) {
    if (g_pvz2_hud_gl.context==context) memset(&g_pvz2_hud_gl,0,sizeof(g_pvz2_hud_gl));
}

static bool pvz2_hud_gl_init(bool es3) {
    uint8_t *bytes=malloc(65536);
    FILE *file=bytes ? fopen("romfs:/port/buttons.png","rb") : NULL;
    size_t size=file ? fread(bytes,1,65536,file) : 0;
    if (file) fclose(file);
    uint32_t *icons=NULL;
    int w=0,h=0;
    if (size && size<65536)
        (void)apk64_image_decode_rgba(bytes,size,&icons,&w,&h,NULL);
    free(bytes);
    uint32_t *atlas=icons && w==PVZ2_ICON_WIDTH && h==PVZ2_ICON_HEIGHT ?
        calloc(PVZ2_HUD_WIDTH*PVZ2_ICON_HEIGHT,sizeof(*atlas)) : NULL;
    if (atlas) pvz2_hud_add_art(atlas,icons);
    free(icons);
    if (!atlas) return false;

    static const char fragment[]=
        "precision highp float; varying vec2 vUV; uniform sampler2D uTex;"
        "void main(){gl_FragColor=texture2D(uTex,vUV);}";
    g_pvz2_hud_gl.program=portrait_create_program(&g_pvz2_hud_gl.sampler,fragment);
    glGenBuffers(1,&g_pvz2_hud_gl.vbo);
    if (es3) glGenVertexArrays(1,&g_pvz2_hud_gl.vao);
    glGenTextures(1,&g_pvz2_hud_gl.texture);
    const bool ok=g_pvz2_hud_gl.program && g_pvz2_hud_gl.vbo && g_pvz2_hud_gl.texture &&
        (!es3 || g_pvz2_hud_gl.vao);
    if (ok) {
        glBindTexture(GL_TEXTURE_2D,g_pvz2_hud_gl.texture);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
        GLint alignment, unpack[4];
        glGetIntegerv(GL_UNPACK_ALIGNMENT,&alignment);
        glPixelStorei(GL_UNPACK_ALIGNMENT,4);
        const GLenum fields[]={GL_UNPACK_ROW_LENGTH,GL_UNPACK_SKIP_PIXELS,GL_UNPACK_SKIP_ROWS};
        if (es3) {
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&unpack[3]);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);
            for (size_t i=0; i<3; ++i) {
                glGetIntegerv(fields[i],&unpack[i]);
                glPixelStorei(fields[i],0);
            }
        }
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,PVZ2_HUD_WIDTH,PVZ2_ICON_HEIGHT,0,GL_RGBA,GL_UNSIGNED_BYTE,atlas);
        if (es3) {
            for (size_t i=0; i<3; ++i) glPixelStorei(fields[i],unpack[i]);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER,(GLuint)unpack[3]);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT,alignment);
    }
    free(atlas);
    return ok;
}

typedef struct Pvz2HudVertex { GLfloat x,y,u,v; } Pvz2HudVertex;

static void pvz2_hud_quad(Pvz2HudVertex **out, Pvz2Rect rect, Pvz2Rect source) {
    const float left=2.0f*rect.x/PVZ2_POINTER_WIDTH-1, right=2.0f*(rect.x+rect.w)/PVZ2_POINTER_WIDTH-1;
    const float top=1-2.0f*rect.y/PVZ2_POINTER_HEIGHT, bottom=1-2.0f*(rect.y+rect.h)/PVZ2_POINTER_HEIGHT;
    const float u0=(source.x+0.5f)/PVZ2_HUD_WIDTH, u1=(source.x+source.w-0.5f)/PVZ2_HUD_WIDTH;
    const float v0=(source.y+0.5f)/PVZ2_ICON_HEIGHT, v1=(source.y+source.h-0.5f)/PVZ2_ICON_HEIGHT;
    const Pvz2HudVertex quad[]={
        {left,top,u0,v0},{left,bottom,u0,v1},{right,bottom,u1,v1},
        {left,top,u0,v0},{right,bottom,u1,v1},{right,top,u1,v0},
    };
    memcpy(*out,quad,sizeof(quad));
    *out+=6;
}

static void pvz2_hud_outline(Pvz2HudVertex **out, Pvz2Rect r, int color, int width) {
    if (r.w<2*width || r.h<2*width) return;
    const Pvz2Rect pixel={PVZ2_ICON_WIDTH+color,64,1,1};
    pvz2_hud_quad(out,(Pvz2Rect){r.x,r.y,r.w,width},pixel);
    pvz2_hud_quad(out,(Pvz2Rect){r.x,r.y+r.h-width,r.w,width},pixel);
    pvz2_hud_quad(out,(Pvz2Rect){r.x,r.y+width,width,r.h-2*width},pixel);
    pvz2_hud_quad(out,(Pvz2Rect){r.x+r.w-width,r.y+width,width,r.h-2*width},pixel);
}

static bool pvz2_hud_gl_draw(EGLContext context, bool es3, int width, int height, Pvz2Pointer p) {
    if (g_pvz2_hud_gl.context!=context) {
        memset(&g_pvz2_hud_gl,0,sizeof(g_pvz2_hud_gl));
        g_pvz2_hud_gl.context=context;
    }
    if (g_pvz2_hud_gl.failed) return false;
    GLboolean discard=GL_FALSE;
    if (es3) {
        GLboolean feedback=GL_FALSE, paused=GL_FALSE;
        glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE,&feedback);
        glGetBooleanv(GL_TRANSFORM_FEEDBACK_PAUSED,&paused);
        if (feedback && !paused) return false;
        discard=glIsEnabled(GL_RASTERIZER_DISCARD);
    }
    Apk64PortraitGlState saved;
    portrait_save_gl_state(&saved,es3);
    glActiveTexture(GL_TEXTURE0);
    if (!g_pvz2_hud_gl.program && !pvz2_hud_gl_init(es3)) {
        g_pvz2_hud_gl.failed=true;
        portrait_restore_gl_state(&saved);
        APK64_LOGCW("DIAG","pvz2 hud outcome=unavailable phase=atlas-or-shader");
        return false;
    }
    const Pvz2LawnHud hud=pvz2_lawn_hud_snapshot();
    Pvz2HudVertex vertices[(PVZ2_BADGE_COUNT+9)*6],*out=vertices;
    const Pvz2Rect inner={hud.seed.x+2,hud.seed.y+2,hud.seed.w-4,hud.seed.h-4};
    pvz2_hud_outline(&out,inner,1,2);
    pvz2_hud_outline(&out,hud.tile,2,2);
    static const Pvz2Rect sprites[]={
        {576,0,120,96},{696,0,120,96},{96,0,96,96},{192,0,96,96},
        {288,0,96,96},{816,0,139,96},{384,0,96,96},
    };
    for (unsigned i=0; i<PVZ2_BADGE_COUNT; ++i) {
        if (!(hud.visible&(1u<<i))) continue;
        const int w=sprites[i].w*20/96;
        const int x=(int)fmaxf(2,fminf(PVZ2_POINTER_WIDTH-w-2,hud.badges[i].x-w*0.5f));
        const int y=(int)fmaxf(2,fminf(PVZ2_POINTER_HEIGHT-22,hud.badges[i].y-10));
        pvz2_hud_quad(&out,(Pvz2Rect){x,y,w,20},sprites[i]);
    }
    pvz2_hud_quad(&out,(Pvz2Rect){(int)p.x-2,(int)p.y-2,PVZ2_LEAF_SIZE,PVZ2_LEAF_SIZE},
        (Pvz2Rect){PVZ2_ICON_WIDTH,p.pressed?PVZ2_LEAF_SIZE:0,PVZ2_LEAF_SIZE,PVZ2_LEAF_SIZE});

    GLint blend[6], sampler=0;
    const GLenum fields[]={GL_BLEND_EQUATION_RGB,GL_BLEND_EQUATION_ALPHA,GL_BLEND_SRC_RGB,
                          GL_BLEND_DST_RGB,GL_BLEND_SRC_ALPHA,GL_BLEND_DST_ALPHA};
    for (size_t i=0; i<6; ++i) glGetIntegerv(fields[i],&blend[i]);
    if (es3) {
        glGetIntegerv(GL_SAMPLER_BINDING,&sampler);
        glBindSampler(0,0);
        glBindVertexArray(g_pvz2_hud_gl.vao);
    }
    glBindFramebuffer(es3?GL_DRAW_FRAMEBUFFER:GL_FRAMEBUFFER,0);
    glViewport(0,0,width,height);
    glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_CULL_FACE);
    if (discard) glDisable(GL_RASTERIZER_DISCARD);
    glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);
    glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(g_pvz2_hud_gl.program);
    glUniform1i(g_pvz2_hud_gl.sampler,0);
    glBindTexture(GL_TEXTURE_2D,g_pvz2_hud_gl.texture);
    glBindBuffer(GL_ARRAY_BUFFER,g_pvz2_hud_gl.vbo);
    glBufferData(GL_ARRAY_BUFFER,(GLsizeiptr)((out-vertices)*sizeof(*vertices)),vertices,GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glEnableVertexAttribArray(1);
    glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,sizeof(*vertices),NULL);
    glVertexAttribPointer(1,2,GL_FLOAT,GL_FALSE,sizeof(*vertices),(void *)(2*sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLES,0,(GLsizei)(out-vertices));

    glBlendEquationSeparate(blend[0],blend[1]);
    glBlendFuncSeparate(blend[2],blend[3],blend[4],blend[5]);
    if (es3) glBindSampler(0,(GLuint)sampler);
    if (discard) glEnable(GL_RASTERIZER_DISCARD);
    portrait_restore_gl_state(&saved);
    if (hud.visible && !g_pvz2_hud_gl.logged) {
        APK64_LOGCI("DIAG","pvz2 hud outcome=draw-issued badges=0x%x grid=%d",hud.visible,hud.tile.w>0);
        g_pvz2_hud_gl.logged=true;
    }
    return true;
}
