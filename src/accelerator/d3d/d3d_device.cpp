#include "d3d_device.h"

#include "d3d_device_context.h"
#include "d3d_texture2d.h"

#include <common/assert.h>
#include <common/except.h>
#include <common/log.h>
#include <common/utf.h>

#include <tbb/concurrent_queue.h>
#include <tbb/concurrent_unordered_map.h>

#include <d3d11_4.h>

#include <GL/glew.h>
#include <GL/wglew.h>

#include <atlcomcli.h>
#include <mutex>
#include <thread>

namespace caspar { namespace accelerator { namespace d3d {
struct d3d_device::impl : public std::enable_shared_from_this<impl>
{
    using texture_queue_t = tbb::concurrent_bounded_queue<std::shared_ptr<d3d_texture2d>>;

    mutable std::mutex                                     device_pools_mutex_;
    tbb::concurrent_unordered_map<size_t, texture_queue_t> device_pools_;

    std::wstring                        adaptor_name_ = L"N/A";
    std::shared_ptr<ID3D11Device>       device_;
    std::shared_ptr<d3d_device_context> ctx_;
    std::mutex                          ctx_mutex_;
    CComPtr<ID3D11Query>                copy_query_;

    impl()
    {
        HRESULT hr;

        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

        D3D_FEATURE_LEVEL feature_levels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        UINT num_feature_levels = sizeof(feature_levels) / sizeof(feature_levels[0]);

        D3D_FEATURE_LEVEL selected_level = D3D_FEATURE_LEVEL_9_3;

        ID3D11Device*        pdev = nullptr;
        ID3D11DeviceContext* pctx = nullptr;

        hr = D3D11CreateDevice(nullptr,
                               D3D_DRIVER_TYPE_HARDWARE,
                               nullptr,
                               flags,
                               feature_levels,
                               num_feature_levels,
                               D3D11_SDK_VERSION,
                               &pdev,
                               &selected_level,
                               &pctx);

        if (hr == E_INVALIDARG) {
            // DirectX 11.0 platforms will not recognize D3D_FEATURE_LEVEL_11_1
            // so we need to retry without it
            hr = D3D11CreateDevice(nullptr,
                                   D3D_DRIVER_TYPE_HARDWARE,
                                   nullptr,
                                   flags,
                                   &feature_levels[1],
                                   num_feature_levels - 1,
                                   D3D11_SDK_VERSION,
                                   &pdev,
                                   &selected_level,
                                   &pctx);
        }

        if (SUCCEEDED(hr)) {
            device_ = std::shared_ptr<ID3D11Device>(pdev, [](ID3D11Device* p) {
                if (p)
                    p->Release();
            });
            ctx_    = std::make_shared<d3d_device_context>(pctx);

            CComQIPtr<ID3D11Device1> d3d11_1(device_.get());
            if (!d3d11_1) {
                return;
            }

            /* needs to support extended resource sharing */
            D3D11_FEATURE_DATA_D3D11_OPTIONS opts = {};
            hr = d3d11_1->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &opts, sizeof(opts));
            if (FAILED(hr) || !opts.ExtendedResourceSharing) {
                CASPAR_THROW_EXCEPTION(bad_alloc() << msg_info(L"Device does not support ExtendedResourceSharing"));
            }

            {
                CComQIPtr<IDXGIDevice> dxgi_dev = device_.get();
                if (dxgi_dev) {
                    IDXGIAdapter* dxgi_adapt = nullptr;
                    hr                       = dxgi_dev->GetAdapter(&dxgi_adapt);
                    if (SUCCEEDED(hr)) {
                        DXGI_ADAPTER_DESC desc;
                        hr = dxgi_adapt->GetDesc(&desc);
                        dxgi_adapt->Release();
                        if (SUCCEEDED(hr)) {
                            adaptor_name_ = u16(desc.Description);
                        }
                    }
                }
            }

            // The immediate context is used from the CEF UI thread, while the GL interop locks textures of this
            // device from the OpenGL thread
            CComQIPtr<ID3D11Multithread> multithread(ctx_->context());
            if (multithread)
                multithread->SetMultithreadProtected(TRUE);

            D3D11_QUERY_DESC query_desc = {D3D11_QUERY_EVENT, 0};
            hr                          = device_->CreateQuery(&query_desc, &copy_query_);
            if (FAILED(hr))
                CASPAR_THROW_EXCEPTION(bad_alloc() << msg_info(L"Failed to create d3d11 query"));

            CASPAR_LOG(info) << L"D3D11: Selected adapter: " << adaptor_name_;

            CASPAR_LOG(info) << L"D3D11: Selected feature level: " << selected_level;
        } else
            CASPAR_THROW_EXCEPTION(bad_alloc() << msg_info(L"Failed to create d3d11 device"));
    }

    std::shared_ptr<d3d_texture2d> create_texture(UINT width, UINT height, DXGI_FORMAT format)
    {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width                = width;
        desc.Height               = height;
        desc.MipLevels            = 1;
        desc.ArraySize            = 1;
        desc.Format               = format;
        desc.SampleDesc.Count     = 1;
        desc.Usage                = D3D11_USAGE_DEFAULT;
        desc.BindFlags            = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        // Not shared: the texture never leaves this device, and Intel fails to register a shared texture with the
        // GL interop (ERROR_OPEN_FAILED) unless it also gets a share handle through wglDXSetResourceShareHandleNV
        desc.MiscFlags = 0;

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &tex)))
            CASPAR_THROW_EXCEPTION(bad_alloc() << msg_info(L"Failed to create d3d11 texture"));

        return std::make_shared<d3d_texture2d>(tex);
    }

    bool copy_shared_texture(void* handle, std::shared_ptr<d3d_texture2d>& dst)
    {
        CComQIPtr<ID3D11Device1> dev = device_.get();
        if (!dev)
            return false;

        CComPtr<ID3D11Texture2D> src;
        if (FAILED(dev->OpenSharedResource1((HANDLE)(uintptr_t)handle, __uuidof(ID3D11Texture2D), (void**)&src)))
            return false;

        D3D11_TEXTURE2D_DESC desc;
        src->GetDesc(&desc);

        if (!dst || dst->width() != desc.Width || dst->height() != desc.Height || dst->format() != desc.Format)
            dst = create_texture(desc.Width, desc.Height, desc.Format);

        std::lock_guard<std::mutex> lock(ctx_mutex_);

        auto ctx = ctx_->context();
        ctx->CopyResource(dst->texture(), src);

        // Wait for the copy, so that the source can go back to CEF's pool when the caller returns
        ctx->End(copy_query_);
        ctx->Flush();
        BOOL done = FALSE;
        while (ctx->GetData(copy_query_, &done, sizeof(done), 0) == S_FALSE)
            std::this_thread::yield();

        return true;
    }
};

d3d_device::d3d_device()
    : impl_(new impl())
{
}

d3d_device::~d3d_device() {}

std::wstring d3d_device::adapter_name() const { return impl_->adaptor_name_; }

void* d3d_device::device() const { return impl_->device_.get(); }

std::shared_ptr<d3d_device_context> d3d_device::immedidate_context() { return impl_->ctx_; }

bool d3d_device::copy_shared_texture(void* handle, std::shared_ptr<d3d_texture2d>& dst)
{
    return impl_->copy_shared_texture(handle, dst);
}

const std::shared_ptr<d3d_device>& d3d_device::get_device()
{
    static std::shared_ptr<d3d_device> device = []() -> std::shared_ptr<d3d_device> {
        if (!WGLEW_NV_DX_interop2) {
            // Device doesn't support the extension, so skip
            return nullptr;
        }

        try {
            return std::make_shared<d3d_device>();
        } catch (...) {
            CASPAR_LOG_CURRENT_EXCEPTION();
        }

        return nullptr;
    }();

    return device;
}
}}} // namespace caspar::accelerator::d3d