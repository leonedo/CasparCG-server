#include "d3d_texture2d.h"

#include <common/gl/gl_check.h>
#include <common/log.h>

#include <GL/glew.h>
#include <GL/wglew.h>
#include <atlcomcli.h>

#include "../ogl/util/device.h"

#include <mutex>
#include <sstream>

namespace caspar { namespace accelerator { namespace d3d {

namespace {

std::string to_hex(DWORD value)
{
    std::stringstream str;
    str << std::hex << value;
    return str.str();
}

// Diagnostics: describe the D3D texture and the GL texture the interop gives us for it. This only queries state
// (no GL() checks, so nothing throws), and reports any GL error the queries raise.
void log_interop_texture(ID3D11Texture2D* texture, GLuint gl_texture_id)
{
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);

    std::wstringstream d3d;
    d3d << L"D3D11 interop texture: " << desc.Width << L"x" << desc.Height << L", DXGI format " << desc.Format
        << L", mip levels " << desc.MipLevels << L", array size " << desc.ArraySize << L", samples "
        << desc.SampleDesc.Count << L", usage " << desc.Usage << std::hex << L", bind flags 0x" << desc.BindFlags
        << L", misc flags 0x" << desc.MiscFlags;
    CASPAR_LOG(info) << d3d.str();

    std::wstringstream pending;
    for (GLenum err = glGetError(); err != GL_NO_ERROR; err = glGetError())
        pending << L" " << err;
    CASPAR_LOG(info) << L"GL errors pending after registering and locking the interop texture:"
                     << (pending.str().empty() ? L" none" : pending.str());

    GLint immutable_format = -1, immutable_levels = -1, min_filter = -1, mag_filter = -1, base_level = -1,
          max_level = -1, internal_format = -1, width = -1, height = -1;
    const GLboolean is_texture = glIsTexture(gl_texture_id);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable_format);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_IMMUTABLE_LEVELS, &immutable_levels);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_MIN_FILTER, &min_filter);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_MAG_FILTER, &mag_filter);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_BASE_LEVEL, &base_level);
    glGetTextureParameteriv(gl_texture_id, GL_TEXTURE_MAX_LEVEL, &max_level);
    glGetTextureLevelParameteriv(gl_texture_id, 0, GL_TEXTURE_INTERNAL_FORMAT, &internal_format);
    glGetTextureLevelParameteriv(gl_texture_id, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(gl_texture_id, 0, GL_TEXTURE_HEIGHT, &height);

    std::wstringstream errors;
    for (GLenum err = glGetError(); err != GL_NO_ERROR; err = glGetError())
        errors << L" " << err;

    std::wstringstream gl;
    gl << L"GL interop texture " << gl_texture_id << L": is texture " << static_cast<int>(is_texture)
       << L", immutable format " << immutable_format << L", immutable levels " << immutable_levels << std::hex
       << L", min filter 0x" << min_filter << L", mag filter 0x" << mag_filter << std::dec << L", base level "
       << base_level << L", max level " << max_level << std::hex << L", internal format 0x" << internal_format
       << std::dec << L", level 0 " << width << L"x" << height << L", GL errors from these queries:"
       << (errors.str().empty() ? L" none" : errors.str());
    CASPAR_LOG(info) << gl.str();
}

} // namespace

d3d_texture2d::d3d_texture2d(ID3D11Texture2D* tex)
    : texture_(tex)
{
    D3D11_TEXTURE2D_DESC desc;
    texture_->GetDesc(&desc);
    width_  = desc.Width;
    height_ = desc.Height;
    format_ = desc.Format;
}

d3d_texture2d::~d3d_texture2d()
{
    const std::shared_ptr<ogl::device> ogl = ogl_.lock();
    if (ogl != nullptr) {
        // The cleanup must happen be done on the opengl thread
        ogl->dispatch_sync([&] {
            const std::shared_ptr<void> interop = ogl->d3d_interop();
            if (texture_handle_ != nullptr && interop != nullptr) {
                if (locked_)
                    wglDXUnlockObjectsNV(interop.get(), 1, &texture_handle_);
                wglDXUnregisterObjectNV(interop.get(), texture_handle_);
                texture_handle_ = nullptr;
                locked_         = false;
            }

            if (gl_texture_id_ != 0) {
                GL(glDeleteTextures(1, &gl_texture_id_));
                gl_texture_id_ = 0;
            }
        });
    }

    if (texture_ != nullptr) {
        texture_->Release();
        texture_ = nullptr;
    }
}

void d3d_texture2d::gen_gl_texture(std::shared_ptr<ogl::device> ogl)
{
    if (gl_texture_id_ != 0 || texture_ == nullptr)
        return;

    ogl_ = ogl;

    const std::shared_ptr<void> interop = ogl->d3d_interop();
    if (!interop) {
        CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("d3d interop not setup to bind shared d3d texture."));
    }

    ogl->dispatch_sync([&] {
        GL(glGenTextures(1, &gl_texture_id_));

        texture_handle_ =
            wglDXRegisterObjectNV(interop.get(), texture_, gl_texture_id_, GL_TEXTURE_2D, WGL_ACCESS_READ_ONLY_NV);
        if (!texture_handle_) {
            const auto error = GetLastError();
            GL(glDeleteTextures(1, &gl_texture_id_));
            gl_texture_id_ = 0;
            CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to bind shared d3d texture (error 0x" +
                                                                   to_hex(error) + ")."));
        }

        // The texture the interop creates has a single level but keeps the default mipmapped min filter and max
        // level, so it is incomplete and some drivers (Intel) then refuse glCopyImageSubData from it.
        GL(glTextureParameteri(gl_texture_id_, GL_TEXTURE_MIN_FILTER, GL_LINEAR));
        GL(glTextureParameteri(gl_texture_id_, GL_TEXTURE_MAG_FILTER, GL_LINEAR));
        GL(glTextureParameteri(gl_texture_id_, GL_TEXTURE_BASE_LEVEL, 0));
        GL(glTextureParameteri(gl_texture_id_, GL_TEXTURE_MAX_LEVEL, 0));
    });
}

void d3d_texture2d::lock_gl_texture()
{
    const std::shared_ptr<ogl::device> ogl     = ogl_.lock();
    const std::shared_ptr<void>        interop = ogl ? ogl->d3d_interop() : nullptr;
    if (texture_handle_ == nullptr || interop == nullptr) {
        CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Shared d3d texture is not registered."));
    }

    if (locked_)
        return;

    if (!wglDXLockObjectsNV(interop.get(), 1, &texture_handle_)) {
        CASPAR_THROW_EXCEPTION(gl::ogl_exception() << msg_info("Failed to lock shared d3d texture."));
    }
    locked_ = true;

    static std::once_flag logged;
    std::call_once(logged, [&] { log_interop_texture(texture_, gl_texture_id_); });
}

void d3d_texture2d::unlock_gl_texture()
{
    const std::shared_ptr<ogl::device> ogl     = ogl_.lock();
    const std::shared_ptr<void>        interop = ogl ? ogl->d3d_interop() : nullptr;
    if (!locked_ || texture_handle_ == nullptr || interop == nullptr)
        return;

    wglDXUnlockObjectsNV(interop.get(), 1, &texture_handle_);
    locked_ = false;
}

}}} // namespace caspar::accelerator::d3d