#include "SkinConverter.h"
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h"
#include "Logger.h"
#include <stdexcept>
#include <limits>

std::vector<uint8_t> SkinConverter::pngToSkinData(const std::vector<uint8_t>& pngData,
    int& width, int& height) {
    int channels;
    unsigned char* image = stbi_load_from_memory(
        pngData.data(),
        static_cast<int>(pngData.size()),
        &width,
        &height,
        &channels,
        STBI_rgb_alpha // 强制转换为RGBA
    );

    if (!image) {
        LOG(LOG_ERROR, "[skin] failed to load PNG: ", stbi_failure_reason());
        return {};
    }

    // 像素尺寸来自 PNG 头（不可信输入）：原来 `width * height * 4` 是 int 乘法，
    // 大尺寸下会溢出成负数或小正数，vector 构造按错误长度拷贝 → 越界读/崩溃。
    // 统一提升到 size_t 计算，并先拒绝非正尺寸。
    if (width <= 0 || height <= 0) {
        stbi_image_free(image);
        LOG(LOG_ERROR, "[skin] invalid image size ", width, "x", height);
        return {};
    }
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    const size_t bytes = pixels * 4;
    std::vector<uint8_t> result(image, image + bytes);
    stbi_image_free(image);

    return result;
}

std::vector<uint8_t> SkinConverter::skinDataToPng(const std::vector<uint8_t>& skinData,
    int width, int height) {
    // 同一口径：先判非正尺寸，再用 size_t 算期望字节数，避免 int 溢出后
    // 长度校验恒假（放过错误输入）或恒真（拒绝正确输入）。
    if (width <= 0 || height <= 0) {
        throw std::invalid_argument("Invalid skin dimensions");
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    if (skinData.size() != expected) {
        throw std::invalid_argument("Invalid skin data size for given dimensions");
    }
    // stride 与 data 长度同量级（width*4 <= expected），expected 已受 size_t 约束；
    // stb 的 stride 形参是 int，这里显式确认不会溢出。
    if (expected > static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument("Skin data too large");
    }

    std::vector<uint8_t> pngData;

    // 使用stb_image_write将RGBA数据写入内存中的PNG
    const int written = stbi_write_png_to_func(
        [](void* context, void* data, int size) {
            auto& buffer = *static_cast<std::vector<uint8_t>*>(context);
            buffer.insert(buffer.end(),
                static_cast<uint8_t*>(data),
                static_cast<uint8_t*>(data) + size);
        },
        &pngData,
        width,
        height,
        4, // RGBA
        skinData.data(),
        width * 4 // stride
    );

    if (written == 0 || pngData.empty()) {
        LOG(LOG_ERROR, "[skin] failed to write PNG ", width, "x", height);
    }

    return pngData;
}

bool SkinConverter::isValidSkinSize(int width, int height) {
    return (width == 64 && height == 32) ||  // 传统皮肤
        (width == 64 && height == 64) ||  // 高清皮肤
        (width == 128 && height == 64) || // 宽皮肤
        (width == 128 && height == 128);  // 最高清皮肤
}