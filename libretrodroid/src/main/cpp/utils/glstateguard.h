/*
 *     Copyright (C) 2026  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef LIBRETRODROID_GLSTATEGUARD_H
#define LIBRETRODROID_GLSTATEGUARD_H

#include <GLES3/gl3.h>
#include <array>

namespace libretrodroid {

/**
 * Preserves OpenGL ES state across LibretroDroid frontend rendering and
 * framebuffer maintenance when a hardware-accelerated core is active.
 */
class ScopedGLStateGuard {
public:
    ScopedGLStateGuard(bool restoreFullState, bool isolateVAO, bool isOpenGLES3)
        : restoreFullState(restoreFullState),
          isolateVAO(isolateVAO),
          isOpenGLES3(isOpenGLES3) {
        if (!restoreFullState && !isolateVAO) {
            return;
        }

        if (isolateVAO && isOpenGLES3) {
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVAO);
            if (previousVAO != 0) {
                glBindVertexArray(0);
            }
        }

        if (!restoreFullState) {
            if (isOpenGLES3) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            }
            return;
        }

        glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
        if (isolateVAO) {
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousArrayBuffer);
            glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &previousElementArrayBuffer);
            if (isOpenGLES3) {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            }
        }
        if (isOpenGLES3) {
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
            glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
            glGetIntegerv(GL_RENDERBUFFER_BINDING, &previousRenderbuffer);
        } else {
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
            previousReadFramebuffer = previousDrawFramebuffer;
        }

        glGetIntegerv(GL_ACTIVE_TEXTURE, &previousActiveTexture);
        if (previousActiveTexture < GL_TEXTURE0 || previousActiveTexture > GL_TEXTURE0 + 3) {
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousExtraTextureBinding);
        }
        for (GLint i = 0; i < 4; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTextureBindings[i]);
            if (isOpenGLES3) {
                glGetIntegerv(GL_SAMPLER_BINDING, &previousSamplerBindings[i]);
                if (previousSamplerBindings[i] != 0) {
                    glBindSampler(static_cast<GLuint>(i), 0);
                }
            }
        }
        glActiveTexture(GL_TEXTURE0);

        glGetIntegerv(GL_VIEWPORT, previousViewport.data());
        glGetFloatv(GL_COLOR_CLEAR_VALUE, previousClearColor.data());
        glGetBooleanv(GL_COLOR_WRITEMASK, previousColorMask.data());
        glGetBooleanv(GL_DEPTH_WRITEMASK, &previousDepthMask);
        glGetIntegerv(GL_STENCIL_WRITEMASK, &previousStencilMask);
        glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &previousStencilBackMask);

        depthTestEnabled = glIsEnabled(GL_DEPTH_TEST);
        scissorTestEnabled = glIsEnabled(GL_SCISSOR_TEST);
        stencilTestEnabled = glIsEnabled(GL_STENCIL_TEST);
        cullFaceEnabled = glIsEnabled(GL_CULL_FACE);
        blendEnabled = glIsEnabled(GL_BLEND);
    }

    ~ScopedGLStateGuard() {
        if (!restoreFullState && !isolateVAO) {
            return;
        }

        if (restoreFullState) {
            setCapability(GL_DEPTH_TEST, depthTestEnabled);
            setCapability(GL_SCISSOR_TEST, scissorTestEnabled);
            setCapability(GL_STENCIL_TEST, stencilTestEnabled);
            setCapability(GL_CULL_FACE, cullFaceEnabled);
            setCapability(GL_BLEND, blendEnabled);

            glColorMask(
                previousColorMask[0],
                previousColorMask[1],
                previousColorMask[2],
                previousColorMask[3]
            );
            glDepthMask(previousDepthMask);
            glStencilMaskSeparate(GL_FRONT, static_cast<GLuint>(previousStencilMask));
            glStencilMaskSeparate(GL_BACK, static_cast<GLuint>(previousStencilBackMask));
            glClearColor(
                previousClearColor[0],
                previousClearColor[1],
                previousClearColor[2],
                previousClearColor[3]
            );
            glViewport(
                previousViewport[0],
                previousViewport[1],
                previousViewport[2],
                previousViewport[3]
            );

            for (GLint i = 0; i < 4; ++i) {
                glActiveTexture(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTextureBindings[i]));
                if (isOpenGLES3) {
                    glBindSampler(static_cast<GLuint>(i), static_cast<GLuint>(previousSamplerBindings[i]));
                }
            }
            glActiveTexture(static_cast<GLenum>(previousActiveTexture));
            if (previousActiveTexture < GL_TEXTURE0 || previousActiveTexture > GL_TEXTURE0 + 3) {
                glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousExtraTextureBinding));
            }

            if (isOpenGLES3) {
                glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(previousRenderbuffer));
                if (previousDrawFramebuffer == previousReadFramebuffer) {
                    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer));
                } else {
                    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer));
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousReadFramebuffer));
                }
            } else {
                glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(previousDrawFramebuffer));
            }

            glUseProgram(static_cast<GLuint>(previousProgram));

            if (isolateVAO) {
                // Restore VAO 0's element array buffer before rebinding previousVAO.
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLuint>(previousElementArrayBuffer));
                glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(previousArrayBuffer));
            }
        } else {
            glBindBuffer(GL_ARRAY_BUFFER, 0);
        }

        if (isolateVAO && isOpenGLES3 && previousVAO != 0) {
            glBindVertexArray(static_cast<GLuint>(previousVAO));
        }
    }

    ScopedGLStateGuard(const ScopedGLStateGuard&) = delete;
    ScopedGLStateGuard& operator=(const ScopedGLStateGuard&) = delete;

private:
    static void setCapability(GLenum capability, GLboolean enabled) {
        if (enabled == GL_TRUE) {
            glEnable(capability);
        } else {
            glDisable(capability);
        }
    }

    bool restoreFullState = false;
    bool isolateVAO = false;
    bool isOpenGLES3 = false;

    GLint previousVAO = 0;
    GLint previousProgram = 0;
    GLint previousArrayBuffer = 0;
    GLint previousElementArrayBuffer = 0;
    GLint previousDrawFramebuffer = 0;
    GLint previousReadFramebuffer = 0;
    GLint previousRenderbuffer = 0;
    GLint previousActiveTexture = GL_TEXTURE0;
    GLint previousExtraTextureBinding = 0;
    std::array<GLint, 4> previousTextureBindings = { 0, 0, 0, 0 };
    std::array<GLint, 4> previousSamplerBindings = { 0, 0, 0, 0 };
    std::array<GLint, 4> previousViewport = { 0, 0, 0, 0 };
    std::array<GLfloat, 4> previousClearColor = { 0.0F, 0.0F, 0.0F, 0.0F };
    std::array<GLboolean, 4> previousColorMask = { GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
    GLboolean previousDepthMask = GL_TRUE;
    GLint previousStencilMask = 0xFF;
    GLint previousStencilBackMask = 0xFF;

    GLboolean depthTestEnabled = GL_FALSE;
    GLboolean scissorTestEnabled = GL_FALSE;
    GLboolean stencilTestEnabled = GL_FALSE;
    GLboolean cullFaceEnabled = GL_FALSE;
    GLboolean blendEnabled = GL_FALSE;
};

} // namespace libretrodroid

#endif // LIBRETRODROID_GLSTATEGUARD_H
