/* Guest regression: cc test_zink_texture.c -o test_zink_texture -lgbm -lEGL -lGLESv2
 * Run with the kbase guest profile and compare ZINK_DESCRIPTORS=lazy vs db. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "shader err: %s\n", log);
        exit(2);
    }
    return s;
}

int main(void) {
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open card0"); return 1; }
    struct gbm_device *gbm = gbm_create_device(fd);
    if (!gbm) { fprintf(stderr, "gbm_create_device failed\n"); return 1; }

    PFNEGLGETPLATFORMDISPLAYEXTPROC get_plat =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC create_surf =
        (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
    EGLDisplay dpy = get_plat
        ? get_plat(EGL_PLATFORM_GBM_KHR, gbm, NULL)
        : eglGetDisplay((EGLNativeDisplayType)gbm);
    EGLint maj = 0, min = 0;
    if (!eglInitialize(dpy, &maj, &min)) { fprintf(stderr, "eglInitialize failed\n"); return 1; }
    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
        EGL_NONE
    };
    EGLConfig cfgs[64];
    EGLint ncfg = 0;
    eglChooseConfig(dpy, cfg_attrs, cfgs, 64, &ncfg);
    EGLConfig cfg = NULL;
    for (int i = 0; i < ncfg; i++) {
        EGLint vid = 0;
        eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid);
        if (vid == GBM_FORMAT_XRGB8888) { cfg = cfgs[i]; break; }
    }
    if (!cfg) { fprintf(stderr, "no XRGB8888 EGL config (ncfg=%d)\n", ncfg); return 1; }

    EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    struct gbm_surface *gsurf = gbm_surface_create(gbm, 1200, 2600,
        GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
    EGLSurface surf = create_surf
        ? create_surf(dpy, cfg, gsurf, NULL)
        : eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gsurf, NULL);
    if (surf == EGL_NO_SURFACE || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "surface/makeCurrent failed: 0x%x\n", eglGetError());
        return 1;
    }

    printf("GL_RENDERER: %s\n", (const char *)glGetString(GL_RENDERER));

    /* Upload a known color. Placement depends on the driver. */
    uint8_t *tex_data = malloc(512 * 512 * 4);
    for (int y = 0; y < 512; y++) {
        for (int x = 0; x < 512; x++) {
            uint8_t *p = tex_data + (y * 512 + x) * 4;
            p[0] = 0xCC; /* R=204 */
            p[1] = 0x66; /* G=102 */
            p[2] = 0x33; /* B=51 */
            p[3] = 0xFF; /* A=255 */
        }
    }
    GLuint src_tex = 0;
    glGenTextures(1, &src_tex);
    glBindTexture(GL_TEXTURE_2D, src_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 512, 512, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_data);
    free(tex_data);

    /* 2. Create an offscreen FBO texture */
    GLuint fbo_tex = 0, fbo = 0;
    glGenTextures(1, &fbo_tex);
    glBindTexture(GL_TEXTURE_2D, fbo_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 512, 512, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbo_tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "FBO incomplete!\n");
        return 1;
    }

    const char *vs_src =
        "#version 300 es\n"
        "const vec2 pos[3] = vec2[3](vec2(-1.0,-1.0), vec2(3.0,-1.0), vec2(-1.0,3.0));\n"
        "out vec2 uv;\n"
        "void main() { gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0); uv = pos[gl_VertexID]*0.5+0.5; }\n";
    const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "uniform sampler2D u_tex;\n"
        "in vec2 uv;\n"
        "out vec4 o_col;\n"
        "void main() { o_col = texture(u_tex, uv); }\n";
    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile_shader(GL_VERTEX_SHADER, vs_src));
    glAttachShader(prog, compile_shader(GL_FRAGMENT_SHADER, fs_src));
    glLinkProgram(prog);
    GLint linked = GL_FALSE;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) { fprintf(stderr, "program link failed\n"); return 2; }
    glUseProgram(prog);

    for (int frame = 0; frame < 60; frame++) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, 512, 512);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, 1200, 2600);
        glBindTexture(GL_TEXTURE_2D, fbo_tex);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        if (!eglSwapBuffers(dpy, surf)) {
            fprintf(stderr, "eglSwapBuffers failed at frame %d: 0x%x\n", frame, eglGetError());
            return 1;
        }
        struct gbm_bo *bo = gbm_surface_lock_front_buffer(gsurf);
        if (!bo) { fprintf(stderr, "lock_front_buffer failed at frame %d\n", frame); return 1; }
        if (frame == 0 || frame == 59) {
            int dmabuf_fd = gbm_bo_get_fd(bo);
            uint32_t stride = gbm_bo_get_stride(bo);
            uint64_t mod = gbm_bo_get_modifier(bo);
            uint8_t *map = mmap(NULL, (size_t)stride * 2600, PROT_READ, MAP_SHARED, dmabuf_fd, 0);
            if (map == MAP_FAILED) { perror("mmap dmabuf"); return 1; }
            uint8_t *p = map + (size_t)1300 * stride + 600 * 4;
            printf("frame=%d mod=0x%llx stride=%u pixel(600,1300)=[B=%u G=%u R=%u X=%u]\n",
                   frame, (unsigned long long)mod, stride, p[0], p[1], p[2], p[3]);
            int ok = (p[0] == 0x33 && p[1] == 0x66 && p[2] == 0xCC);
            munmap(map, (size_t)stride * 2600);
            close(dmabuf_fd);
            if (!ok) {
                fprintf(stderr, "PIXEL MISMATCH! Expected [B=51 G=102 R=204]\n");
                return 3;
            }
        }
        gbm_surface_release_buffer(gsurf, bo);
    }

    printf("ZINK_TEXTURE_60FRAMES_PASSED\n");
    return 0;
}
