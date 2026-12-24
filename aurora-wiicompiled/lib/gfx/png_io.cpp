#include "png_io.hpp"

#include <memory>
#include <vector>

#include "../io.hpp"
#include "png.h"

#include <cstring>

static aurora::Module Log("aurora::gfx::png");

namespace aurora::gfx::png {

struct PngStructs {
  png_structp pStruct = nullptr;
  png_infop pInfo = nullptr;

  ~PngStructs() {
    png_destroy_read_struct(&pStruct, &pInfo, nullptr);
  }
};

struct MemoryCursor {
  ArrayRef<uint8_t> bytes;
  size_t pos = 0;
};

static void readPngData(png_structp png, png_bytep data, const size_t length) {
  auto* cursor = static_cast<MemoryCursor*>(png_get_io_ptr(png));
  if (length > cursor->bytes.size() - cursor->pos) {
    png_error(png, "unexpected end of data");
  }
  std::memcpy(data, cursor->bytes.data() + cursor->pos, length);
  cursor->pos += length;
}

std::optional<ConvertedTexture> parse_png_bytes(ArrayRef<uint8_t> bytes) noexcept {
  PngStructs structs{};
  MemoryCursor cursor{bytes};

  structs.pStruct = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  if (!structs.pStruct) {
    Log.error("png_create_read_struct failed");
    return std::nullopt;
  }

  structs.pInfo = png_create_info_struct(structs.pStruct);
  if (!structs.pInfo) {
    Log.error("png_create_info_struct failed");
    return std::nullopt;
  }

  constexpr png_uint_32 kMaxPngDim = 8192u;
  constexpr uint64_t kMaxPngDecodedBytes = 256ull * 1024ull * 1024ull;
  png_set_user_limits(structs.pStruct, kMaxPngDim, kMaxPngDim);

  struct DecodeState {
    std::vector<png_bytep> rowPointers;
    ByteBuffer imageData{};
    png_uint_32 width = 0;
    png_uint_32 height = 0;
  };
  auto state = std::make_unique<DecodeState>();

  if (setjmp(png_jmpbuf(structs.pStruct))) {
    Log.error("libpng encountered an error");
    return std::nullopt;
  }

  png_set_read_fn(structs.pStruct, &cursor, readPngData);
  png_read_info(structs.pStruct, structs.pInfo);

  int bit_depth = 0, color_type = 0, interlace_type = 0, compression_type = 0, filter_type = 0;
  if (!png_get_IHDR(structs.pStruct, structs.pInfo, &state->width, &state->height, &bit_depth, &color_type,
                    &interlace_type, &compression_type, &filter_type)) {
    Log.error("libpng unable to read IHDR");
    return std::nullopt;
  }
  if (state->width == 0 || state->height == 0 || state->width > kMaxPngDim || state->height > kMaxPngDim) {
    Log.error("libpng rejected out-of-bounds PNG dimensions {}x{}", state->width, state->height);
    return std::nullopt;
  }

  // Always read as RGBA8.
  png_set_gray_to_rgb(structs.pStruct);
  png_set_filler(structs.pStruct, 0xFF, PNG_FILLER_AFTER);
  png_set_expand(structs.pStruct);
  png_set_strip_16(structs.pStruct);

  png_read_update_info(structs.pStruct, structs.pInfo);
  const size_t rowBytes = png_get_rowbytes(structs.pStruct, structs.pInfo);
  const uint64_t expectedRowBytes = static_cast<uint64_t>(state->width) * 4ull;
  if (rowBytes != expectedRowBytes) {
    Log.error("libpng unexpected row stride {} for width {}", rowBytes, state->width);
    return std::nullopt;
  }
  const uint64_t totalBytes = static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(state->height);
  if (totalBytes == 0 || totalBytes > kMaxPngDecodedBytes || totalBytes > SIZE_MAX) {
    Log.error("libpng decoded image exceeds safety budget ({} bytes)", totalBytes);
    return std::nullopt;
  }

  state->rowPointers.resize(state->height);
  state->imageData = ByteBuffer{static_cast<size_t>(totalBytes)};
  if (state->imageData.data() == nullptr) {
    Log.error("libpng failed to allocate {} bytes", totalBytes);
    return std::nullopt;
  }

  for (uint32_t row = 0; row < state->height; ++row) {
    state->rowPointers[row] = state->imageData.data() + static_cast<size_t>(row) * rowBytes;
  }

  png_read_image(structs.pStruct, state->rowPointers.data());
  png_read_end(structs.pStruct, nullptr);

  return ConvertedTexture{
    .format = wgpu::TextureFormat::RGBA8Unorm,
    .width = state->width,
    .height = state->height,
    .mips = 1,
    .data = std::move(state->imageData)
  };
}

std::optional<ConvertedTexture>
load_png_file(const std::filesystem::path& path) noexcept {
  constexpr size_t kMaxPngFileBytes = 128u * 1024u * 1024u;
  auto file = io::open_file(path, "rb");
  if (!file) {
    Log.error("failed to open file: {}", io::fs_path_to_string(path));
    return std::nullopt;
  }
  const Sint64 end = SDL_GetIOSize(file.get());
  if (end <= 0 || static_cast<uint64_t>(end) > kMaxPngFileBytes) {
    Log.error("refusing oversized or empty png file: {}", io::fs_path_to_string(path));
    return std::nullopt;
  }
  const size_t fileSize = static_cast<size_t>(end);
  ByteBuffer bytes{fileSize};
  if (bytes.data() == nullptr || bytes.size() != fileSize) {
    return std::nullopt;
  }
  if (!io::read_at(file.get(), 0, bytes.data(), fileSize)) {
    Log.error("failed to read file: {}", io::fs_path_to_string(path));
    return std::nullopt;
  }
  return parse_png_bytes(bytes);
}
}
