// The console's linear texture layout (the Xbox layout word 0x100, the one XGSuggestSwizzleMode recommends).
//
// Facts measured by the Port of the Americas notes (docs/retrospect: abi_matrix 8.4/8.12 and the same title's
// XGTextureAddressComputer::GetResourceLayout): subresources are packed in D3D12 order (subresource = mip + layer *
// mipLevels; a volume's depth slices are inside its single layer); each row is padded to 256 bytes
// (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT); each subresource starts at a 512-byte-aligned offset; array slices are spaced
// uniformly by `array_slice_stride`; the resource's total size is rounded up to 64 KiB (at least 64 KiB). A block
// format's row is whole 4x4 blocks, padded to 256 bytes too.
//
// Shared by the xg_xs texture computer (slot 2 GetResourceLayout, slot 8 CopyIntoSubresource), the Vulkan device
// (device slot 133 refresh of a placed linear texture's VkImage) and their tests, so they cannot drift apart.
#pragma once
#include <array>
#include <cstdint>

namespace rt::xbox_texture {

inline constexpr std::uint32_t linear_layout = 0x100;
inline constexpr std::uint32_t row_pitch_alignment = 256;
inline constexpr std::uint32_t subresource_alignment = 512;
inline constexpr std::uint32_t total_size_alignment = 65536;

struct FormatInfo {
    std::uint32_t bytes_per_block = 0;  // 0: not modelled
    std::uint32_t block_dim = 1;        // 4 for block-compressed formats
};

// DXGI format families as the console layout uses them (bytes per texel or per 4x4 block, block dimension).
inline FormatInfo format_info(std::uint32_t format) {
    switch (format) {
    case 1: case 2: case 3: case 4: return {16, 1};
    case 5: case 6: case 7: case 8: return {12, 1};
    case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17: case 18: case 19: case 20:
    case 21: case 22: return {8, 1};
    case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33: case 34:
    case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: case 44: case 45: case 46:
    case 47: case 67: case 87: case 88: case 90: case 91: case 92: case 93: return {4, 1};
    case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57: case 58: case 59:
    case 85: case 86: case 115: return {2, 1};
    case 60: case 61: case 62: case 63: case 64: case 65: return {1, 1};
    case 70: case 71: case 72: case 79: case 80: case 81: return {8, 4};
    case 73: case 74: case 75: case 76: case 77: case 78: case 82: case 83: case 84: case 94: case 95: case 96:
    case 97: case 98: case 99: return {16, 4};
    default: return {0, 1};
    }
}

// Bytes per texel of a DXGI_FORMAT in the linear layout, or 0 when not modelled or block-compressed.
inline std::uint32_t texel_bytes(std::uint32_t format) {
    const FormatInfo info = format_info(format);
    return info.block_dim == 1 ? info.bytes_per_block : 0;
}

// A description resolved for the linear layout: dimensions, layers and mips, and the total byte count.
struct LinearTexture {
    std::uint64_t width = 0;
    std::uint64_t height = 0;
    std::uint64_t depth = 0;   // volume depth; 1 for a 1D or 2D texture
    std::uint32_t layers = 0;  // array slices; 1 for a volume
    std::uint32_t mips = 0;
    std::uint32_t bytes_per_block = 0;
    std::uint32_t block_dim = 1;
    bool volume = false;
    std::uint64_t array_slice_stride = 0;
    std::uint64_t bytes = 0;  // total, 64 KiB aligned and at least 64 KiB
};

struct SubresourceLayout {
    std::uint64_t offset = 0;
    std::uint32_t row_pitch = 0;       // 256-byte aligned
    std::uint32_t rows = 0;            // rows (4x4 block rows for block formats)
    std::uint32_t depth = 0;           // volume depth slices; 1 otherwise
    std::uint32_t width_elements = 0;  // texels, or blocks for block formats
    std::uint32_t pitch_pixels = 0;    // padded row width in texels (row_pitch / bytes_per_block * block_dim)
    std::uint32_t padded_width_elements = 0;
    std::uint32_t padded_width_pixels = 0;
    std::uint64_t slice_pitch = 0;     // row_pitch * rows
    std::uint64_t size = 0;            // slice_pitch * depth
};

// Full mip chain length of a 1D, 2D or 3D description of this size, as slot 8 resolved a zero MipLevels.
inline std::uint32_t full_mips(std::uint64_t width, std::uint64_t height, std::uint64_t depth = 1) {
    std::uint64_t m = width > height ? width : height;
    if (depth > m) m = depth;
    std::uint32_t count = 0;
    do {
        ++count;
        m >>= 1;
    } while (m);
    return count;
}

inline constexpr std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Resolve a description for the linear layout. False for a dimension outside 1D..3D (D3D12's 2..4), a size or
// format the layout has no model for.
inline bool make_linear_texture(std::uint32_t dimension, std::uint64_t width, std::uint64_t height,
                                std::uint32_t depth_or_array, std::uint32_t mip_levels, std::uint32_t format,
                                LinearTexture& out) {
    const FormatInfo info = format_info(format);
    if (!info.bytes_per_block || !width || !height || !depth_or_array || width > 0xffffffffull ||
        dimension < 2 || dimension > 4)
        return false;
    out = {};
    out.width = width;
    out.height = height;
    out.bytes_per_block = info.bytes_per_block;
    out.block_dim = info.block_dim;
    out.volume = dimension == 4;
    out.layers = out.volume ? 1u : depth_or_array;
    out.depth = out.volume ? depth_or_array : 1u;
    out.mips = mip_levels ? mip_levels : full_mips(width, height, out.volume ? out.depth : 1);

    const auto mip_extent = [&](std::uint32_t mip) {
        const std::uint64_t w = (width >> mip) ? (width >> mip) : 1;
        const std::uint64_t h = (height >> mip) ? (height >> mip) : 1;
        const std::uint64_t d = out.volume ? ((out.depth >> mip) ? (out.depth >> mip) : 1) : 1;
        return std::array<std::uint64_t, 3>{w, h, d};
    };
    std::uint64_t cursor = 0;
    for (std::uint32_t slice = 0; slice < out.layers; ++slice) {
        for (std::uint32_t mip = 0; mip < out.mips; ++mip) {
            cursor = align_up(cursor, subresource_alignment);
            const auto [w, h, d] = mip_extent(mip);
            const std::uint64_t blocks_x = (w + out.block_dim - 1) / out.block_dim;
            const std::uint64_t blocks_y = (h + out.block_dim - 1) / out.block_dim;
            const std::uint64_t row_pitch = align_up(blocks_x * out.bytes_per_block, row_pitch_alignment);
            const std::uint64_t size = row_pitch * blocks_y * d;
            cursor += size;
        }
        cursor = align_up(cursor, subresource_alignment);
        if (slice == 0) out.array_slice_stride = cursor;
    }
    out.bytes = align_up(cursor, total_size_alignment);
    if (out.bytes < total_size_alignment) out.bytes = total_size_alignment;
    if (out.array_slice_stride == 0) out.array_slice_stride = out.bytes;
    return true;
}

inline std::uint32_t subresource_count(const LinearTexture& texture) { return texture.layers * texture.mips; }

// The layout of `subresource` (D3D12 order: mip + layer * mipLevels). False past the texture.
inline bool subresource_layout(const LinearTexture& texture, std::uint32_t subresource, SubresourceLayout& out) {
    if (subresource >= subresource_count(texture)) return false;
    std::uint64_t cursor = 0;
    for (std::uint32_t slice = 0; slice < texture.layers; ++slice) {
        for (std::uint32_t mip = 0; mip < texture.mips; ++mip) {
            cursor = align_up(cursor, subresource_alignment);
            const std::uint64_t w = (texture.width >> mip) ? (texture.width >> mip) : 1;
            const std::uint64_t h = (texture.height >> mip) ? (texture.height >> mip) : 1;
            const std::uint64_t d = texture.volume ? ((texture.depth >> mip) ? (texture.depth >> mip) : 1) : 1;
            const std::uint64_t blocks_x = (w + texture.block_dim - 1) / texture.block_dim;
            const std::uint64_t blocks_y = (h + texture.block_dim - 1) / texture.block_dim;
            const std::uint64_t row_pitch = align_up(blocks_x * texture.bytes_per_block, row_pitch_alignment);
            const std::uint64_t size = row_pitch * blocks_y * d;
            if (slice * texture.mips + mip == subresource) {
                out = {};
                out.offset = cursor;
                out.row_pitch = static_cast<std::uint32_t>(row_pitch);
                out.rows = static_cast<std::uint32_t>(blocks_y);
                out.depth = static_cast<std::uint32_t>(d);
                out.width_elements = static_cast<std::uint32_t>(blocks_x);
                out.padded_width_elements = static_cast<std::uint32_t>(row_pitch / texture.bytes_per_block);
                out.padded_width_pixels = out.padded_width_elements * texture.block_dim;
                out.pitch_pixels = out.padded_width_pixels;
                out.slice_pitch = row_pitch * blocks_y;
                out.size = size;
                return true;
            }
            cursor += size;
        }
        cursor = align_up(cursor, subresource_alignment);
    }
    return false;
}

}  // namespace rt::xbox_texture
