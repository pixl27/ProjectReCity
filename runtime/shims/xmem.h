#pragma once

#include <cstddef>
#include <cstdint>

namespace rt::xmem {

bool commit_physical_range(const void* address, std::size_t size);
bool commit_physical_pages(const std::uint64_t* page_array, std::size_t count);

// A DirectStorage request's destination (or source) given as a list of 64 KiB physical page numbers (the numbers
// XMemAllocatePhysicalPages hands out). `offset` is the byte offset into the first page; `size` bytes are written
// from (or read into) `data`. Each page's backing in its section view is committed first, so the bytes are visible
// at every address the page is mapped to. False for a null array when bytes are needed, an unknown page number or
// a commit failure.
bool write_physical_pages(const std::uint64_t* page_array, std::size_t page_count, std::size_t offset,
                          const void* data, std::size_t size);
bool read_physical_pages(const std::uint64_t* page_array, std::size_t page_count, std::size_t offset, void* data,
                         std::size_t size);

}
