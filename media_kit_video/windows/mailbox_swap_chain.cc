// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2026 Predidit.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "mailbox_swap_chain.h"

#include <iostream>
#include <new>

MailboxSwapChain::~MailboxSwapChain() {
  ReleaseSlots();
}

HRESULT MailboxSwapChain::Create(ID3D11Device* device,
                                  int32_t width,
                                  int32_t height,
                                  std::unique_ptr<MailboxSwapChain>* out) {
  if (!device || !out) return E_INVALIDARG;

  std::unique_ptr<MailboxSwapChain> p(new (std::nothrow) MailboxSwapChain());
  if (!p) return E_OUTOFMEMORY;

  p->device_ = device;
  p->width_ = (width > 0) ? width : 1;
  p->height_ = (height > 0) ? height : 1;

  {
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    const HRESULT hr2 = ctx.As(&p->context4_);
    if (FAILED(hr2)) {
      std::cout << "media_kit: MailboxSwapChain: ID3D11DeviceContext4 not available "
                   "(hr=0x" << std::hex << hr2 << std::dec << ")" << std::endl;
      return hr2;
    }
  }

  const HRESULT hr = p->AllocateSlots();
  if (FAILED(hr)) {
    return hr;
  }

  *out = std::move(p);
  return S_OK;
}

void MailboxSwapChain::ProducerCommit() {
  std::lock_guard<std::mutex> lock(mutex_);

  auto& ws = slots_[write_slot_];
  context4_->Signal(ws.fence.Get(), ++ws.fence_value);

  // This runs one full render-cycle after the *previous* Signal was enqueued.
  // By then the D3D11 runtime has had ample opportunity to submit the prior
  // command buffer to the GPU, so GetCompletedValue() is far more likely to
  // have advanced than it would be inside ConsumerAcquire (which can be
  // called microseconds after the Signal).  The check is non-blocking: if
  // the fence isn't done yet, we simply try again next frame.
  //
  // On success we do a combined promotion CAS on mailbox_state_:
  //   (has_pending=1, pending=P, completed=C, free=F)
  //   → (has_pending=0, extra=C, completed=P, free=F)
  // and copy P into the fixed present texture handed to Flutter.
  {
    uint32_t snap = mailbox_state_.load(std::memory_order_acquire);
    if (snap & (1u << 6)) {  // has_pending
      const int pend = static_cast<int>((snap >> 4) & 0x3u);
      const int comp = static_cast<int>((snap >> 2) & 0x3u);
      const int fr   = static_cast<int>( snap        & 0x3u);
      if (slots_[pend].fence->GetCompletedValue() >=
          slots_[pend].fence_value) {
        const uint32_t snap_desired =
            (static_cast<uint32_t>(comp) << 4) |
            (static_cast<uint32_t>(pend) << 2) |
            static_cast<uint32_t>(fr);
        if (mailbox_state_.compare_exchange_strong(
                snap, snap_desired,
                std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
          // 把刚被提升为 completed 的槽位拷进固定呈现纹理。
          // 4 个槽位仍然负责防撕裂与 fence 同步，但交给 Flutter 的句柄恒定：
          // 引擎 external_texture_d3d 只在句柄变化时才重建 EGL 共享面，
          // 句柄轮转会带来每帧一次的重建开销，且任一时刻拿到失效/尺寸不符的
          // 句柄就会打印 "Binding D3D surface failed."。
          // 拷贝与 mpv 的渲染共用同一个 immediate context，顺序天然有保证。
          CopyToPresent(pend);
        }
        // CAS failure means no concurrent writer exists (ProducerCommit is
        // called from a single producer thread); the only way it can fail is
        // if mailbox_state_ was already has_pending=0, which means nothing
        // to promote.
      }
    }
  }

  // Desired state:
  //   has_pending = 1
  //   pending     = write_slot_          (new latest frame)
  //   completed   = old completed_slot   (unchanged)
  //   free        = old pending_or_extra (recycled: was old pending or extra_free)
  //
  // new write_slot_ (producer-private) = old free_slot.
  uint32_t expected = mailbox_state_.load(std::memory_order_relaxed);
  while (true) {
    const int old_free      = static_cast<int>( expected        & 0x3u);
    const int old_completed = static_cast<int>((expected >> 2)  & 0x3u);
    const int old_poe       = static_cast<int>((expected >> 4)  & 0x3u);
    const uint32_t desired =
        (1u << 6) |
        (static_cast<uint32_t>(write_slot_)   << 4) |
        (static_cast<uint32_t>(old_completed) << 2) |
        static_cast<uint32_t>(old_poe);
    if (mailbox_state_.compare_exchange_weak(
            expected, desired,
            std::memory_order_release,
            std::memory_order_relaxed)) {
      write_slot_ = old_free;
      break;
    }
  }
}

HANDLE MailboxSwapChain::ConsumerAcquire() {
  // 始终返回固定呈现纹理的句柄：句柄恒定，Flutter 引擎只需建一次 EGL 共享面。
  // 内容由 ProducerCommit 每帧从最新完成的槽位 CopyResource 过来。
  return present_slot_.shared_handle;
}

HRESULT MailboxSwapChain::Resize(int32_t width, int32_t height) {
  std::lock_guard<std::mutex> lock(mutex_);
  // 内部 4 个槽位的句柄不再直接交给 Flutter，可以立即释放；
  // 呈现纹理的句柄仍可能被引擎最后一帧引用，保留一代再释放。
  if (present_slot_.shared_handle) {
    retired_present_ = std::move(present_slot_);
    present_slot_ = TextureSlot{};
  }
  present_rtv_.Reset();
  ReleaseSlots();
  width_ = (width > 0) ? width : 1;
  height_ = (height > 0) ? height : 1;
  mailbox_state_.store(57u, std::memory_order_relaxed);
  write_slot_ = 0;
  return AllocateSlots();
}

HRESULT MailboxSwapChain::AllocateSlots() {
  Microsoft::WRL::ComPtr<ID3D11Device5> device5;
  {
    const HRESULT hr =
        device_->QueryInterface(__uuidof(ID3D11Device5), (void**)&device5);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: ID3D11Device5 not available "
                   "(hr=0x" << std::hex << hr << std::dec << ")" << std::endl;
      return hr;
    }
  }

  for (int i = 0; i < 4; ++i) {
    HRESULT hr = CreateSharedTexture(slots_[i]);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: slot " << i
                << " allocation failed" << std::endl;
      return hr;
    }

    hr = device5->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                              __uuidof(ID3D11Fence),
                              (void**)&slots_[i].fence);
    if (FAILED(hr)) {
      std::cout << "media_kit: MailboxSwapChain: CreateFence slot " << i
                << " failed (hr=0x" << std::hex << hr << std::dec << ")"
                << std::endl;
      return hr;
    }
    slots_[i].fence_value = 0;
  }

  // 固定呈现纹理：只交给 Flutter，不参与 mailbox 轮转，也不需要 fence。
  const HRESULT hr = CreateSharedTexture(present_slot_);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: present texture allocation failed"
              << std::endl;
    return hr;
  }

  // 首次拷贝之前先清成黑色：句柄一旦交给 Flutter 就会被立即采样，
  // 未初始化的显存内容会闪一帧花屏。
  if (SUCCEEDED(device_->CreateRenderTargetView(present_slot_.texture.Get(),
                                                nullptr, &present_rtv_))) {
    ClearPresentLocked();
  }

  return S_OK;
}

void MailboxSwapChain::ClearPresent() {
  std::lock_guard<std::mutex> lock(mutex_);
  ClearPresentLocked();
}

void MailboxSwapChain::ClearPresentLocked() {
  if (!present_rtv_ || !present_slot_.texture) {
    return;
  }
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  context4_->ClearRenderTargetView(present_rtv_.Get(), black);
  // 空闲时不会有其它提交，必须显式 Flush，否则清黑指令可能一直留在命令缓冲里。
  context4_->Flush();
}

HRESULT MailboxSwapChain::CreateSharedTexture(TextureSlot& slot) {
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = static_cast<UINT>(width_);
  desc.Height = static_cast<UINT>(height_);
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.SampleDesc.Quality = 0;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = 0;
  desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;

  HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &slot.texture);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: CreateTexture2D failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    return hr;
  }

  Microsoft::WRL::ComPtr<IDXGIResource> resource;
  hr = slot.texture.As(&resource);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: As<IDXGIResource> failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    return hr;
  }

  hr = resource->GetSharedHandle(&slot.shared_handle);
  if (FAILED(hr)) {
    std::cout << "media_kit: MailboxSwapChain: GetSharedHandle failed (hr=0x"
              << std::hex << hr << std::dec << ")" << std::endl;
    return hr;
  }

  return S_OK;
}

void MailboxSwapChain::CopyToPresent(int slot) {
  if (!present_slot_.texture) return;
  if (slot < 0 || slot >= 4) return;
  if (!slots_[slot].texture) return;
  context4_->CopyResource(present_slot_.texture.Get(),
                          slots_[slot].texture.Get());
}

void MailboxSwapChain::ReleaseSlots() {
  for (auto& slot : slots_) {
    slot.texture.Reset();
    slot.shared_handle = nullptr;
    slot.fence.Reset();
    slot.fence_value = 0;
  }
}