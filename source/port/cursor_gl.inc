/* Draw the pointer on the default framebuffer, preserving the guest GL state. */
static void pvz2_draw_cursor(EGLDisplay display, EGLSurface surface) {
    const Pvz2Pointer p = pvz2_pointer_snapshot();
    if (!p.visible) return;
    static _Thread_local bool skipped_logged, drawn_logged;
    if (eglGetCurrentSurface(EGL_DRAW) != surface) {
        if (!skipped_logged) {
            APK64_LOGCI("DIAG", "pvz2 cursor outcome=skipped reason=draw-surface surface=%p", (void *)surface);
            skipped_logged = true;
        }
        return;
    }
    /* Switch Mesa presents these buffers even when eglQuerySurface reports 0x0. */
    Apk64EglDiagSurface window = {0};
    EGLint version = 0;
    if (!snapshot_diag_surface(surface, &window) || !window.is_window || window.display != display ||
        window.width <= 0 || window.height <= 0 ||
        !eglQueryContext(display, eglGetCurrentContext(), EGL_CONTEXT_CLIENT_VERSION, &version)) {
        if (!skipped_logged) {
            APK64_LOGCI("DIAG", "pvz2 cursor outcome=skipped surface=%p size=%dx%d client=%d",
                        (void *)surface, window.width, window.height, version);
            skipped_logged = true;
        }
        return;
    }
    const int width = window.width, height = window.height;
    if (pvz2_hud_gl_draw(eglGetCurrentContext(),version>=3,width,height,p)) return;
    const int x = p.x * (width - 1) / (PVZ2_POINTER_WIDTH - 1);
    const int y = height - 1 - p.y * (height - 1) / (PVZ2_POINTER_HEIGHT - 1);
    const GLenum target = version >= 3 ? GL_DRAW_FRAMEBUFFER : GL_FRAMEBUFFER;
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    const GLboolean discard = version >= 3 && glIsEnabled(GL_RASTERIZER_DISCARD);
    GLint framebuffer, box[4];
    GLfloat color[4];
    GLboolean mask[4];
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    glGetIntegerv(GL_SCISSOR_BOX, box);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, color);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glBindFramebuffer(target, 0);
    if (discard) glDisable(GL_RASTERIZER_DISCARD);
    glEnable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.04f, 0.07f, 0.06f, 1);
    glScissor(x - 10, y - 3, 21, 7); glClear(GL_COLOR_BUFFER_BIT);
    glScissor(x - 3, y - 10, 7, 21); glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(p.pressed ? 1 : 0.88f, p.pressed ? 0.70f : 1, 0.35f, 1);
    glScissor(x - 9, y - 1, 19, 3); glClear(GL_COLOR_BUFFER_BIT);
    glScissor(x - 1, y - 9, 3, 19); glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(color[0], color[1], color[2], color[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (!scissor) glDisable(GL_SCISSOR_TEST);
    if (discard) glEnable(GL_RASTERIZER_DISCARD);
    glBindFramebuffer(target, framebuffer);
    if (!drawn_logged) {
        APK64_LOGCI("DIAG", "pvz2 cursor outcome=draw-issued surface=%p size=%dx%d pixel=%d,%d client=%d",
                    (void *)surface, width, height, x, y, version);
        drawn_logged = true;
    }
}
