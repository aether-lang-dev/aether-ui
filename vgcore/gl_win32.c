/* vgcore/gl_win32.c — the OpenGL functions vgcore/gl.ae calls that Windows
 * does not export.
 *
 * opengl32.dll is OpenGL 1.1. Everything newer belongs to the driver and is
 * asked for by name, with a context current, through wglGetProcAddress. Each
 * function here asks the first time it is called and keeps the answer; one
 * the driver does not have does nothing and returns 0, and vgcore.gl then
 * reports that its program was not made (gl_ok).
 *
 * Nothing of the toolkit and nothing of vg. */
#ifdef _WIN32
#include <windows.h>
#include <stddef.h>

typedef unsigned int GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef unsigned char GLboolean;
typedef char GLchar;
typedef float GLfloat;
typedef ptrdiff_t GLsizeiptr;

#define FN(ret, name, params, args) \
    ret APIENTRY name params { \
        static ret (APIENTRY *fn) params; \
        if (!fn) fn = (ret (APIENTRY *) params)(void*)wglGetProcAddress(#name); \
        if (!fn) return (ret)0; \
        return fn args; \
    }
#define VFN(name, params, args) \
    void APIENTRY name params { \
        static void (APIENTRY *fn) params; \
        if (!fn) fn = (void (APIENTRY *) params)(void*)wglGetProcAddress(#name); \
        if (fn) fn args; \
    }

VFN(glActiveTexture, (GLenum unit), (unit))
VFN(glGenFramebuffers, (GLsizei n, GLuint* out), (n, out))
VFN(glDeleteFramebuffers, (GLsizei n, const GLuint* ids), (n, ids))
VFN(glBindFramebuffer, (GLenum target, GLuint id), (target, id))
VFN(glFramebufferTexture2D, (GLenum target, GLenum attach, GLenum textarget, GLuint tex, GLint level), (target, attach, textarget, tex, level))
FN(GLenum, glCheckFramebufferStatus, (GLenum target), (target))
VFN(glBlitFramebuffer, (GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter),
    (sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter))
FN(GLuint, glCreateShader, (GLenum kind), (kind))
VFN(glShaderSource, (GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths), (shader, count, strings, lengths))
VFN(glCompileShader, (GLuint shader), (shader))
VFN(glGetShaderiv, (GLuint shader, GLenum name, GLint* out), (shader, name, out))
VFN(glGetShaderInfoLog, (GLuint shader, GLsizei room, GLsizei* len, GLchar* out), (shader, room, len, out))
VFN(glDeleteShader, (GLuint shader), (shader))
FN(GLuint, glCreateProgram, (void), ())
VFN(glAttachShader, (GLuint prog, GLuint shader), (prog, shader))
VFN(glBindAttribLocation, (GLuint prog, GLuint index, const GLchar* name), (prog, index, name))
VFN(glLinkProgram, (GLuint prog), (prog))
VFN(glGetProgramiv, (GLuint prog, GLenum name, GLint* out), (prog, name, out))
VFN(glGetProgramInfoLog, (GLuint prog, GLsizei room, GLsizei* len, GLchar* out), (prog, room, len, out))
VFN(glUseProgram, (GLuint prog), (prog))
VFN(glDeleteProgram, (GLuint prog), (prog))
FN(GLint, glGetUniformLocation, (GLuint prog, const GLchar* name), (prog, name))
VFN(glUniform1i, (GLint loc, GLint v), (loc, v))
VFN(glUniform2f, (GLint loc, GLfloat x, GLfloat y), (loc, x, y))
VFN(glGenVertexArrays, (GLsizei n, GLuint* out), (n, out))
VFN(glDeleteVertexArrays, (GLsizei n, const GLuint* ids), (n, ids))
VFN(glBindVertexArray, (GLuint id), (id))
VFN(glGenBuffers, (GLsizei n, GLuint* out), (n, out))
VFN(glDeleteBuffers, (GLsizei n, const GLuint* ids), (n, ids))
VFN(glBindBuffer, (GLenum target, GLuint id), (target, id))
VFN(glBufferData, (GLenum target, GLsizeiptr size, const void* data, GLenum usage), (target, size, data, usage))
VFN(glEnableVertexAttribArray, (GLuint index), (index))
VFN(glVertexAttribPointer, (GLuint index, GLint size, GLenum kind, GLboolean normalized, GLsizei stride, const void* at), (index, size, kind, normalized, stride, at))
VFN(glVertexAttribDivisor, (GLuint index, GLuint divisor), (index, divisor))
VFN(glDrawArraysInstanced, (GLenum mode, GLint first, GLsizei count, GLsizei instances), (mode, first, count, instances))
#else
typedef int vgcore_gl_win32_is_for_windows;
#endif
