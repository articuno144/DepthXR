#pragma once

#include <d3d11.h>
#include <wrl/client.h>

namespace depthxr {

// Returns once the GPU has finished everything this context has been given. Call it before
// letting go of images that belong to somebody else. OpenXR requires that before a swapchain is
// destroyed. D3D11 keeps the textures of a game until the GPU is done with them, but the NVIDIA
// driver has reset the GPU several times at the moment the host let go of those of a Direct3D 12
// game.
inline void finish_gpu_work(ID3D11DeviceContext* context) {
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
    Microsoft::WRL::ComPtr<ID3D11Query> finished;
    if (FAILED(device->CreateQuery(&desc, &finished))) return;
    context->End(finished.Get());
    // On a lost device GetData fails, which ends the wait as well.
    while (context->GetData(finished.Get(), nullptr, 0, 0) == S_FALSE) {
        Sleep(1);
    }
}

}
