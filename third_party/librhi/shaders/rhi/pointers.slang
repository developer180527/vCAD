// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi/pointers.slang — buffers reached by GPU address (RHI-034, DR-0018).
//
// For data structures that hold pointers: BVHs, linked lists, sparse grids.
// The address is rhiGetBufferAddress(buffer) plus a byte offset, passed in
// two root words (low, high) or stored in another buffer.
//
// RHI_FEATURE_BUFFER_POINTERS only: Vulkan (buffer device address) and Metal
// (a buffer's gpuAddress). DXIL has no pointers, so a D3D12 shader cannot
// import this module; reach D3D12 data through heap indices (rhi.bindless).
module rhi_pointers;

import rhi.indirect;

// The T at `address` (a pointer: index it, or follow its fields).
public T* rhi_pointer<T>(uint64_t address) { return (T*)address; }

// A 64-bit address passed in two root words: low in `firstWord`, high next.
public uint64_t rhi_userAddress(uint firstWord)
{
    return (uint64_t(rhi_userWord(firstWord + 1)) << 32) | uint64_t(rhi_userWord(firstWord));
}
