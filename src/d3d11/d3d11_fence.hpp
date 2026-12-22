#pragma once
#include "d3d11_device.hpp"
#include "util_d3dkmt.h"

namespace dxmt {

struct MTLD3D11Fence : public ID3D11Fence {
  WMT::Reference<WMT::SharedEvent> event;
  D3DKMT_HANDLE local_kmt = 0;
};

HRESULT
CreateFence(MTLD3D11Device *pDevice, UINT64 InitialValue,
            D3D11_FENCE_FLAG Flags, REFIID riid, void **ppFence);

HRESULT
OpenSharedFence(MTLD3D11Device *pDevice, HANDLE hResource,
                REFIID riid, void **ppFence);

/* madeira-bcd: lsfg bridge: a fence whose Metal shared event the caller also wants (d3d11_lsfg_bridge.cpp). */
HRESULT
CreateFenceExposingEvent(MTLD3D11Device *pDevice, UINT64 InitialValue, obj_handle_t *pEvent, ID3D11Fence **ppFence);

} // namespace dxmt