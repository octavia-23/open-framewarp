#include "overlay_dx12.hpp"
#include <algorithm>

namespace rot_overlay {

bool RotOverlayDx12::prepareAux(const OverlaySettings& cfg, RotWarpConstants& c, bool update)
{
    if (cfg.cubic) c.flags |= 8;
    if (cfg.view != DebugView::Normal) c.flags |= 64u << static_cast<unsigned>(cfg.view);
    if (!cfg.temporal() || (c.flags & 1)) {
        auxValid_ = false;
        return true;
    }
    if (!update && !historyCount_) return false;
    const unsigned w = c.size[0], h = c.size[1];
    auto make = [&](Texture& image, unsigned x, unsigned y, DXGI_FORMAT format) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = x;
        d.Height = y;
        d.MipLevels = d.DepthOrArraySize = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        return SUCCEEDED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(image.ReleaseAndGetAddressOf())));
    };
    if (!masks_[0] || !masks_[1] || !continuity_ || masks_[0]->GetDesc().Width != w ||
        masks_[0]->GetDesc().Height != h || (cfg.fill() && !depth_)) {
        if (masks_[0] && !waitGpu(1000)) return false;
        depth_ = 0;
        auxValid_ = false;
        for (auto& image : pull_) image.Reset();
        for (auto& image : push_) image.Reset();
        if (!make(continuity_,1,1,DXGI_FORMAT_R8_UNORM) ||
            !make(masks_[0],w,h,DXGI_FORMAT_R8_UNORM) ||
            !make(masks_[1],w,h,DXGI_FORMAT_R8_UNORM)) return false;
        if (cfg.fill()) {
            unsigned x = (w*5+7)/8, y = (h*5+7)/8;
            for (unsigned i = 0; i < levels; ++i) {
                const bool last = (x == 1 && y == 1) || i+1 == levels;
                if (!make(pull_[i],x,y,DXGI_FORMAT_R16G16B16A16_FLOAT) ||
                    (!last && !make(push_[i],x,y,DXGI_FORMAT_R16G16B16A16_FLOAT))) return false;
                if (last) { depth_ = i+1; break; }
                x = (x+1)/2;
                y = (y+1)/2;
            }
        }
    }
    c.flags = (c.flags & ~4u) | 16u;
    if (cfg.fill()) c.flags |= 32;
    if (historyCount_ && auxValid_) c.flags |= 64;
    return true;
}

void RotOverlayDx12::recordAux(unsigned frame, ID3D12Resource* src, const RotWarpConstants& c,
                              bool update, ID3D12PipelineState* restore, bool profile)
{
    const auto cpu = [&](unsigned i) {
        auto h = heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(frame*page+i)*descStride_;
        return h;
    };
    const auto gpu = [&](unsigned i) {
        auto h = heap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(frame*page+i)*descStride_;
        return h;
    };
    const bool active = (c.flags & 16) != 0;
    const bool fill = (c.flags & 32) != 0;
    const bool refresh = active && (update || !auxValid_);
    auto* prior = historyCount_ ? history_[(historySlot_+2)%3].Get() : src;
    auto* oldMask = masks_[maskIndex_].Get();
    if (refresh) maskIndex_ ^= 1;
    auto* mask = active ? masks_[maskIndex_].Get() : src;
    auto* filled = fill ? (depth_ > 1 ? push_[0].Get() : pull_[0].Get()) : src;
    device_->CreateShaderResourceView(mask,nullptr,cpu(3));
    device_->CreateShaderResourceView(filled,nullptr,cpu(4));
    unsigned slot = 7;
    auto dispatch = [&](unsigned pass, ID3D12Resource* dst, ID3D12Resource* a, ID3D12Resource* b) {
        ID3D12Resource* inputs[] = {a,b,oldMask,pass ? continuity_.Get() : src,pass == 2 ? mask : src};
        for (unsigned i=0; i<5; ++i) device_->CreateShaderResourceView(inputs[i],nullptr,cpu(slot+i));
        device_->CreateUnorderedAccessView(dst,nullptr,nullptr,cpu(slot+5));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {dst,0,D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        cmd_->ResourceBarrier(1,&barrier);
        cmd_->SetPipelineState(auxPso_[pass].Get());
        cmd_->SetComputeRootDescriptorTable(1,gpu(slot));
        cmd_->SetComputeRootDescriptorTable(2,gpu(slot+5));
        const auto d = dst->GetDesc();
        cmd_->Dispatch(UINT((d.Width+7)/8),(d.Height+7)/8,1);
        std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
        cmd_->ResourceBarrier(1,&barrier);
        slot += 6;
    };
    if (profile) stamp(frame,0);
    if (refresh) {
        cmd_->SetComputeRootSignature(rootSig_.Get());
        cmd_->SetComputeRootConstantBufferView(0,cb_->GetGPUVirtualAddress()+frame*256ull);
        dispatch(0,continuity_.Get(),src,prior);
        dispatch(1,mask,src,prior);
    }
    if (profile) stamp(frame,1);
    if (refresh && fill) {
        dispatch(2,pull_[0].Get(),src,prior);
        for (unsigned i=1; i<depth_; ++i) dispatch(3,pull_[i].Get(),pull_[i-1].Get(),src);
        auto* coarse = pull_[depth_-1].Get();
        for (unsigned i=depth_-1; i>0; --i) {
            dispatch(4,push_[i-1].Get(),pull_[i-1].Get(),coarse);
            coarse = push_[i-1].Get();
        }
    }
    if (refresh) {
        cmd_->SetPipelineState(restore);
        auxValid_ = true;
    }
    if (profile) stamp(frame,2);
}

void RotOverlayDx12::stamp(unsigned frame, unsigned index)
{
    cmd_->EndQuery(queries_.Get(),D3D12_QUERY_TYPE_TIMESTAMP,frame*5+index);
}

bool RotOverlayDx12::pollGpuTimes(GpuTimes& times)
{
    if (!frequency_ || !timestamps_ || !fence_) return false;
    const auto done = fence_->GetCompletedValue();
    for (unsigned i=0; i<kFrames; ++i) {
        if (!timerFence_[i] || timerFence_[i]>done) continue;
        void* data = nullptr;
        D3D12_RANGE range{i*40u,(i+1)*40u};
        if (FAILED(timestamps_->Map(0,&range,&data))) return false;
        auto* t = static_cast<const uint64_t*>(data)+i*5;
        const double ms = 1000.0/double(frequency_);
        times = {(t[1]-t[0])*ms,(t[2]-t[1])*ms,(t[3]-t[2])*ms,(t[4]-t[3])*ms};
        D3D12_RANGE none{};
        timestamps_->Unmap(0,&none);
        timerFence_[i] = 0;
        return true;
    }
    return false;
}

} // namespace rot_overlay
