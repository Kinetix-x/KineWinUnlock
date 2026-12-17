#pragma once
#include <windows.h>
#include <cmath>

#pragma comment(lib, "gdi32.lib")

namespace Btwu
{
    // V2 sign-in option, with explicit BGRA masks. Some LogonUI builds
    // flatten the RGB planes and ignore alpha. Use a neutral matte there.
    inline HBITMAP TileLogo()
    {
        constexpr int side = 48;
        BITMAPV5HEADER info{};
        info.bV5Size = sizeof(info);
        info.bV5Width = side;
        info.bV5Height = -side;
        info.bV5Planes = 1;
        info.bV5BitCount = 32;
        info.bV5Compression = BI_BITFIELDS;
        info.bV5RedMask   = 0x00ff0000;
        info.bV5GreenMask = 0x0000ff00;
        info.bV5BlueMask  = 0x000000ff;
        info.bV5AlphaMask = 0xff000000;
        info.bV5CSType = LCS_sRGB;
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO*>(&info),
                                          DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bitmap) return nullptr;

        // Outline in 48px coordinates. The shackle stays attached at the
        // left, with a clear gap on the right even when downsampled.
        auto pixel = static_cast<DWORD*>(bits);
        for (int row = 0; row < side; ++row)
        {
            const float y = row + 0.5f;
            for (int col = 0; col < side; ++col)
            {
                const float x = col - 23.5f;
                const float qx = std::fabs(x) - 10.5f;
                const float qy = std::fabs(y - 32.5f) - 6.f;
                const float body = std::hypot(std::fmax(qx, 0.f), std::fmax(qy, 0.f))
                                 + std::fmin(std::fmax(qx, qy), 0.f) - 4.5f;
                const float arch = y < 14.f
                    ? std::fabs(std::hypot(x, y - 14.f) - 9.5f)
                    : std::hypot(std::fabs(x) - 9.5f, std::fmax(0.f, y - (x < 0 ? 22.f : 14.f)));
                const float keyhole = std::hypot(x, std::fmax(0.f, std::fabs(y - 32.5f) - 2.5f));
                const float distance = std::fmin(std::fabs(body), std::fmin(arch, keyhole));
                const float coverage = std::fmin(1.f, std::fmax(0.f, 2.25f - distance));
                const DWORD alpha = static_cast<DWORD>(255 * coverage + 0.5f);
                const DWORD gray = 122 + (133 * alpha + 127) / 255;
                *pixel++ = (alpha << 24) | (gray * 0x010101u);
            }
        }
        return bitmap;
    }
}
