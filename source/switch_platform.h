/* MIT license; see LICENSE. */

#ifndef PVZ2_SWITCH_PLATFORM_H
#define PVZ2_SWITCH_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

void  *heap_so_base(void);
size_t heap_so_limit(void);

void egl_init_context(void);
void egl_swap_buffers(void);
void egl_exit_context(void);

int platform_etc2_supported(void);

void padUpdate_all(void);
enum {
  PLATFORM_NAV_MENU = 0,
  PLATFORM_NAV_PLANT_SELECT = 1,
  PLATFORM_NAV_LEVEL = 2
};
void platform_set_navigation_context(int context);
int  platform_navigation_context(void);
int  platform_take_menu_activation_edge(void);
int  platform_take_level_start_edge(void);
int  should_quit(void);
int  handle_dock_change(int *w, int *h);
int  is_switch_handheld(void);
int  back_edge_pressed(void);
int  back_edge_released(void);

enum { PTR_DOWN = 1, PTR_MOVE = 2, PTR_UP = 3 };
typedef struct { int id; float x, y, previous_x, previous_y; int phase; } PtrEvent;
int  platform_poll_pointers(PtrEvent *out, int max);
void trigger_touch_draw_capture(int frames);

void request_hud_framebuffer_capture(void);
void request_debug_framebuffer_capture(const char *basename, int trace_frames);

#include <EGL/egl.h>
EGLDisplay eglGetDisplay_fake(EGLNativeDisplayType dpy);
EGLBoolean eglInitialize_fake(EGLDisplay d, EGLint *maj, EGLint *min);
EGLBoolean eglChooseConfig_fake(EGLDisplay d, const EGLint *attrib, EGLConfig *cfgs, EGLint n, EGLint *num);
EGLContext eglCreateContext_fake(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint *attrib);
EGLSurface eglCreateWindowSurface_fake(EGLDisplay d, EGLConfig c, EGLNativeWindowType win, const EGLint *attrib);
EGLBoolean eglMakeCurrent_fake(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext ctx);
EGLBoolean eglSwapBuffers_fake(EGLDisplay d, EGLSurface s);

#include <GLES2/gl2.h>
void glViewport_fake(GLint x, GLint y, GLsizei w, GLsizei h);
void glClearColor_fake(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear_fake(GLbitfield mask);
void glBindFramebuffer_fake(GLenum target, GLuint fb);
void glActiveTexture_fake(GLenum texture);
void glGenTextures_fake(GLsizei n, GLuint *textures);
void glBindTexture_fake(GLenum target, GLuint texture);
void glDeleteTextures_fake(GLsizei n, const GLuint *textures);
GLboolean glIsTexture_fake(GLuint texture);
GLuint glCreateShader_fake(GLenum type);
void glDeleteShader_fake(GLuint shader);
GLboolean glIsShader_fake(GLuint shader);
void gl_surface_validation_begin(uintptr_t game_base);
void gl_surface_validation_end(void);
void glBindBuffer_fake(GLenum target, GLuint buffer);
void glBlendFunc_fake(GLenum sfactor, GLenum dfactor);
void glEnableVertexAttribArray_fake(GLuint index);
void glDisableVertexAttribArray_fake(GLuint index);
void glEnable_fake(GLenum cap);
void glDisable_fake(GLenum cap);
void glColorMask_fake(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha);
void glScissor_fake(GLint x, GLint y, GLsizei width, GLsizei height);
GLint glGetUniformLocation_fake(GLuint program, const GLchar *name);
void glUniform1i_fake(GLint location, GLint value);
void glUniform4f_fake(GLint location, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void glUniform4fv_fake(GLint location, GLsizei count, const GLfloat *v);
void glUniformMatrix4fv_fake(GLint location, GLsizei count, GLboolean transpose,
                             const GLfloat *value);
void glVertexAttribPointer_fake(GLuint index, GLint size, GLenum type,
                                GLboolean normalized, GLsizei stride,
                                const void *pointer);
void glTexImage2D_fake(GLenum target, GLint level, GLint internalformat,
                       GLsizei width, GLsizei height, GLint border, GLenum format,
                       GLenum type, const void *pixels);
void glTexParameteri_fake(GLenum target, GLenum pname, GLint param);
void glTexSubImage2D_fake(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                          GLsizei width, GLsizei height, GLenum format, GLenum type,
                          const void *pixels);
void glCompressedTexImage2D_fake(GLenum target, GLint level, GLenum internalformat,
                                 GLsizei width, GLsizei height, GLint border,
                                 GLsizei image_size, const void *data);
void glUseProgram_fake(GLuint program);
void glDrawArrays_fake(GLenum mode, GLint first, GLsizei count);
void glDrawElements_fake(GLenum mode, GLsizei count, GLenum type, const void *idx);

EGLBoolean eglQuerySurface_fake(EGLDisplay d, EGLSurface s, EGLint attr, EGLint *val);

int  cursor_is_visible(void);
void cursor_get_pos(float *x, float *y);
void cursor_draw(void);

#endif
