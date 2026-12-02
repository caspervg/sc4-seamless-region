#pragma once

// Pure helpers of the capture module: pixel conversion, the two clear color alpha trick, the
// projected city outline, the blocks of tiles of one frame and their reads. No game calls, header only so
// the offline tests build them without a change to the test CMake file.
// Tests: tests/CaptureTests.cpp.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(_M_IX86) || defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define SC4SR_HAS_SSE2 1
#else
#define SC4SR_HAS_SSE2 0
#endif

#include "view/ViewMath.hpp"

namespace CaptureMath
{
    // The levels of a render, in render order: rotation outer, zoom inner, zoom index 0 up to
    // maxZoom (clamped to 0..4). rotations: 0..3, empty means all. Each entry is {rotation, zoom}.
    [[nodiscard]] inline std::vector<std::array<int, 2>> LevelOrder(const int maxZoom,
                                                                    const std::vector<int>& rotations)
    {
        std::array<bool, ViewMath::kRotationCount> wanted{};
        wanted.fill(rotations.empty());
        for (const int r : rotations) {
            if (ViewMath::IsValidRotation(r)) {
                wanted[r] = true;
            }
        }
        const int top = std::clamp(maxZoom, 0, ViewMath::kZoomCount - 1);
        std::vector<std::array<int, 2>> order;
        for (int r = 0; r < ViewMath::kRotationCount; ++r) {
            for (int z = 0; z <= top && wanted[r]; ++z) {
                order.push_back({r, z});
            }
        }
        return order;
    }

    // An opaque color as the snapshot reader gives it back.
    struct Rgb
    {
        uint8_t r = 0, g = 0, b = 0;
        [[nodiscard]] bool operator==(const Rgb&) const = default;
    };

    // Copies w * h pixels of an A8R8G8B8 buffer (bytes B, G, R, X) into RGBA with alpha 255.
    // The source alpha byte is not trusted: back buffers often have no alpha channel.
    inline void ConvertBgraToRgba(const uint8_t* src, const size_t srcStride, const int w, const int h, uint8_t* dst)
    {
#if SC4SR_HAS_SSE2
        const __m128i maskRB = _mm_set1_epi32(0x00FF00FF);
        const __m128i maskG = _mm_set1_epi32(0x0000FF00);
        const __m128i alphaFF = _mm_set1_epi32(static_cast<int>(0xFF000000u));
#endif
        for (int y = 0; y < h; ++y) {
            const uint8_t* s = src + srcStride * static_cast<size_t>(y);
            int x = 0;
#if SC4SR_HAS_SSE2
            for (; x + 4 <= w; x += 4, s += 16, dst += 16) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
                const __m128i rb = _mm_and_si128(v, maskRB);
                const __m128i g = _mm_and_si128(v, maskG);
                const __m128i swapped = _mm_or_si128(_mm_slli_epi32(rb, 16), _mm_srli_epi32(rb, 16));
                const __m128i out = _mm_or_si128(swapped, _mm_or_si128(g, alphaFF));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), out);
            }
#endif
            for (; x < w; ++x, s += 4, dst += 4) {
                dst[0] = s[2];
                dst[1] = s[1];
                dst[2] = s[0];
                dst[3] = 0xff;
            }
        }
    }

    // Copies a w * h RGBA block into a larger RGBA image at (dstX, dstY).
    inline void BlitRgba(const uint8_t* src, const int w, const int h, uint8_t* dst, const int dstWidth, const int dstX,
                         const int dstY)
    {
        for (int y = 0; y < h; ++y) {
            std::memcpy(dst + (static_cast<size_t>(dstY + y) * dstWidth + dstX) * 4, src + static_cast<size_t>(y) * w * 4,
                        static_cast<size_t>(w) * 4);
        }
    }

    [[nodiscard]] inline uint32_t PackRgb(const Rgb key)
    {
        return static_cast<uint32_t>(key.r) | (static_cast<uint32_t>(key.g) << 8) |
               (static_cast<uint32_t>(key.b) << 16);
    }

    [[nodiscard]] inline uint32_t LoadRgb24(const uint8_t* p)
    {
        uint32_t v = 0;
        std::memcpy(&v, p, 4);
        return v & 0x00FFFFFFu;
    }

    // How many of the pixelCount RGBA pixels have exactly the color key.
    [[nodiscard]] inline size_t CountKeyPixels(const uint8_t* rgba, const size_t pixelCount, const Rgb key)
    {
        size_t count = 0;
        const uint32_t target = PackRgb(key);
        size_t i = 0;
#if SC4SR_HAS_SSE2
        const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
        const __m128i keyVec = _mm_set1_epi32(static_cast<int>(target));
        for (; i + 4 <= pixelCount; i += 4) {
            const __m128i v = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rgba + i * 4)), mask);
            const int eq = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v, keyVec)));
            count += static_cast<size_t>(std::popcount(static_cast<unsigned>(eq)));
        }
#endif
        for (; i < pixelCount; ++i) {
            count += static_cast<size_t>(LoadRgb24(rgba + i * 4) == target);
        }
        return count;
    }

    // True when every pixel in the buffer has exactly the color key. Early-outs on the first mismatch.
    [[nodiscard]] inline bool IsAllKeyPixels(const uint8_t* rgba, const size_t pixelCount, const Rgb key)
    {
        const uint32_t target = PackRgb(key);
        size_t i = 0;
#if SC4SR_HAS_SSE2
        const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
        const __m128i keyVec = _mm_set1_epi32(static_cast<int>(target));
        for (; i + 4 <= pixelCount; i += 4) {
            const __m128i v = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rgba + i * 4)), mask);
            if (_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v, keyVec))) != 0xF) {
                return false;
            }
        }
#endif
        for (; i < pixelCount; ++i) {
            if (LoadRgb24(rgba + i * 4) != target) {
                return false;
            }
        }
        return true;
    }

    enum class KeyMix : uint8_t
    {
        None,
        Mixed,
        All,
    };

    // Classifies the w * h rectangle at (x, y) as having no key pixels, all key pixels, or a mix.
    // Early-outs as soon as both a key pixel and a non-key pixel are found.
    [[nodiscard]] inline KeyMix ClassifyKeyPixelsIn(const uint8_t* rgba, const int width, const int x, const int y,
                                                    const int w, const int h, const Rgb key)
    {
        const uint32_t target = PackRgb(key);
        bool hasKey = false;
        bool hasNonKey = false;
#if SC4SR_HAS_SSE2
        const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
        const __m128i keyVec = _mm_set1_epi32(static_cast<int>(target));
#endif
        for (int row = 0; row < h; ++row) {
            const uint8_t* p = rgba + (static_cast<size_t>(y + row) * width + x) * 4;
            int col = 0;
#if SC4SR_HAS_SSE2
            for (; col + 4 <= w; col += 4, p += 16) {
                const __m128i v = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), mask);
                const int eq = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v, keyVec)));
                if (eq != 0) {
                    hasKey = true;
                }
                if (eq != 0xF) {
                    hasNonKey = true;
                }
                if (hasKey && hasNonKey) {
                    return KeyMix::Mixed;
                }
            }
#endif
            for (; col < w; ++col, p += 4) {
                if (LoadRgb24(p) == target) {
                    hasKey = true;
                }
                else {
                    hasNonKey = true;
                }
                if (hasKey && hasNonKey) {
                    return KeyMix::Mixed;
                }
            }
        }
        return hasKey ? KeyMix::All : KeyMix::None;
    }

    // True when at least one pixel in the w * h rectangle at (x, y) has the color key.
    [[nodiscard]] inline bool HasAnyKeyPixelIn(const uint8_t* rgba, const int width, const int x, const int y,
                                               const int w, const int h, const Rgb key)
    {
        const uint32_t target = PackRgb(key);
#if SC4SR_HAS_SSE2
        const __m128i mask = _mm_set1_epi32(0x00FFFFFF);
        const __m128i keyVec = _mm_set1_epi32(static_cast<int>(target));
#endif
        for (int row = 0; row < h; ++row) {
            const uint8_t* p = rgba + (static_cast<size_t>(y + row) * width + x) * 4;
            int col = 0;
#if SC4SR_HAS_SSE2
            for (; col + 4 <= w; col += 4, p += 16) {
                const __m128i v = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), mask);
                if (_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v, keyVec))) != 0) {
                    return true;
                }
            }
#endif
            for (; col < w; ++col, p += 4) {
                if (LoadRgb24(p) == target) {
                    return true;
                }
            }
        }
        return false;
    }

    // The color channel (0 = r, 1 = g, 2 = b) where the two key colors differ most, and that
    // difference (keyB - keyA, signed). The capture needs |difference| >= kMinKeyContrast.
    constexpr int kMinKeyContrast = 128;
    inline void KeyContrast(const Rgb keyA, const Rgb keyB, int& channel, int& difference)
    {
        const std::array<int, 3> d{keyB.r - keyA.r, keyB.g - keyA.g, keyB.b - keyA.b};
        channel = 0;
        for (int c = 1; c < 3; ++c) {
            if (std::abs(d[c]) > std::abs(d[channel])) {
                channel = c;
            }
        }
        difference = d[channel];
    }

    // The two clear color trick. `a` holds a render over the clear color keyA, `b` the same
    // render over keyB. A pixel that is equal in both is opaque. A pixel that follows the clear
    // color is background. In between, coverage = 1 - (b - a) / (keyB - keyA) on the channel
    // with the most contrast, and the color is taken back out of the blend with keyA.
    // Writes the result over `a` (straight alpha). Returns the count of pixels with alpha > 0.
    //
    // Differences below kOpaqueSlack of the contrast count as opaque, so render noise between
    // the two passes does not make holes. Differences above 1 - kOpaqueSlack count as empty.
    //
    // A pixel that really shows some background changes like the clear color on every channel
    // with contrast, by the same fraction: from magenta to green red and blue fall as much as
    // green rises. When the two passes drew different content there (a shadow that SCD3D11's
    // live shadows put in one pass and not the other, an effect), the channels disagree: such a
    // pixel is opaque, with the color of the first pass. A disagreement above kFollowTolerance
    // percent of the contrast counts.
    constexpr int kOpaqueSlackPercent = 6;
    constexpr int kFollowTolerancePercent = 20;
    inline size_t ComposeTwoPasses(uint8_t* a, const uint8_t* b, const size_t pixelCount, const Rgb keyA, const Rgb keyB)
    {
        int channel = 0;
        int contrast = 0;
        KeyContrast(keyA, keyB, channel, contrast);
        if (contrast == 0) {
            return pixelCount;
        }
        const int slack = std::max(1, std::abs(contrast) * kOpaqueSlackPercent / 100);
        const int sign = contrast > 0 ? 1 : -1;
        const int span = std::abs(contrast);
        const std::array<int, 3> key{keyA.r, keyA.g, keyA.b};
        const std::array<int, 3> keyDifference{keyB.r - keyA.r, keyB.g - keyA.g, keyB.b - keyA.b};
        const uint32_t keyA24 = PackRgb(keyA);
        const uint32_t keyB24 = PackRgb(keyB);
        // The fraction of the background on channel c agrees with follow / span.
        // All products are bounded by 255 * 255 * 100 = 6.5M and fit in 32-bit int.
        const auto agrees = [&](const uint8_t* pa, const uint8_t* pb, const int follow) {
            for (int c = 0; c < 3; ++c) {
                const int dc = keyDifference[c];
                const int absDc = std::abs(dc);
                if (c == channel || absDc < kMinKeyContrast / 2) {
                    continue;
                }
                const int followC = (pb[c] - pa[c]) * (dc > 0 ? 1 : -1);
                const int off = std::abs(followC * span - follow * absDc);
                if (off * 100 > kFollowTolerancePercent * span * absDc) {
                    return false;
                }
            }
            return true;
        };

        size_t visible = 0;
        const uint8_t* const end = a + pixelCount * 4;
        for (; a != end; a += 4, b += 4) {
            const uint32_t pa = LoadRgb24(a);
            const uint32_t pb = LoadRgb24(b);
            if (pa == pb) {
                ++visible;  // identical in both passes: opaque
                continue;
            }
            if (pa == keyA24 && pb == keyB24) {
                a[0] = a[1] = a[2] = a[3] = 0;  // exact background key in both passes
                continue;
            }
            // How far the pixel follows the clear color, 0..span.
            const int follow = (b[channel] - a[channel]) * sign;
            if (follow <= slack || !agrees(a, b, follow)) {
                ++visible;  // a[3] is already 255
                continue;
            }
            if (follow >= span - slack) {
                a[0] = a[1] = a[2] = a[3] = 0;
                continue;
            }
            // 0 < alpha < 255: a = alpha * color + (1 - alpha) * keyA.
            const int alpha = 255 - (follow * 255 + span / 2) / span;
            for (int c = 0; c < 3; ++c) {
                const int color = ((a[c] - key[c]) * 255 + key[c] * alpha + alpha / 2) / alpha;
                a[c] = static_cast<uint8_t>(std::clamp(color, 0, 255));
            }
            a[3] = static_cast<uint8_t>(alpha);
            ++visible;
        }
        return visible;
    }

    // Turns every pixel with exactly the color key into transparent black. For a tile where
    // only one pass is known. Returns the count of pixels left.
    inline size_t ClearKeyPixels(uint8_t* rgba, const size_t pixelCount, const Rgb key)
    {
        size_t visible = 0;
        const uint8_t* const end = rgba + pixelCount * 4;
        for (uint8_t* p = rgba; p != end; p += 4) {
            if (p[0] == key.r && p[1] == key.g && p[2] == key.b) {
                p[0] = p[1] = p[2] = p[3] = 0;
            }
            else {
                ++visible;
            }
        }
        return visible;
    }

    // -----------------------------------------------------------------------------------------
    // The outline of a city on the canvas: the convex hull of the 8 projected corners of the
    // box [0, sizeX] x [minHeight, maxHeight] x [0, sizeZ]. Everything the city can draw lies
    // inside it, so a tile outside it is empty without a render.
    // -----------------------------------------------------------------------------------------
    struct CityOutline
    {
        std::array<cS3DVector2, 8> points{};
        int count = 0;  // counter-clockwise in canvas coordinates (y down: clockwise on screen)

        [[nodiscard]] static CityOutline For(const ViewMath::OrthoProjection& projection, const float citySizeX,
                                             const float citySizeZ, const float minHeight, const float maxHeight)
        {
            std::array<cS3DVector2, 8> p{};
            int n = 0;
            for (const float h : {minHeight, maxHeight}) {
                for (const float x : {0.0f, citySizeX}) {
                    for (const float z : {0.0f, citySizeZ}) {
                        p[n++] = projection.WorldToCanvas(cS3DVector3(x, h, z));
                    }
                }
            }
            std::sort(p.begin(), p.end(), [](const cS3DVector2& l, const cS3DVector2& r) {
                return l.fX < r.fX || (l.fX == r.fX && l.fY < r.fY);
            });
            const auto cross = [](const cS3DVector2& o, const cS3DVector2& u, const cS3DVector2& v) {
                return static_cast<double>(u.fX - o.fX) * (v.fY - o.fY) - static_cast<double>(u.fY - o.fY) * (v.fX - o.fX);
            };
            // Andrew's monotone chain. 8 inputs give at most 8 hull points, plus the repeated first.
            std::array<cS3DVector2, 17> hull{};
            int k = 0;
            for (int i = 0; i < n; ++i) {
                while (k >= 2 && cross(hull[k - 2], hull[k - 1], p[i]) <= 0.0) {
                    --k;
                }
                hull[k++] = p[i];
            }
            const int lower = k + 1;
            for (int i = n - 2; i >= 0; --i) {
                while (k >= lower && cross(hull[k - 2], hull[k - 1], p[i]) <= 0.0) {
                    --k;
                }
                hull[k++] = p[i];
            }
            CityOutline outline;
            outline.count = std::min(k - 1, 8);
            std::copy_n(hull.begin(), outline.count, outline.points.begin());
            return outline;
        }

        // The rectangle [x0, x1) x [y0, y1) touches the outline (separating axis test).
        [[nodiscard]] bool Intersects(const float x0, const float y0, const float x1, const float y1) const
        {
            if (count < 3) {
                return true;
            }
            float minX = points[0].fX, maxX = minX, minY = points[0].fY, maxY = minY;
            for (int i = 1; i < count; ++i) {
                minX = std::min(minX, points[i].fX);
                maxX = std::max(maxX, points[i].fX);
                minY = std::min(minY, points[i].fY);
                maxY = std::max(maxY, points[i].fY);
            }
            if (x1 <= minX || x0 >= maxX || y1 <= minY || y0 >= maxY) {
                return false;
            }
            const std::array<cS3DVector2, 4> corners{cS3DVector2(x0, y0), cS3DVector2(x1, y0), cS3DVector2(x1, y1),
                                                     cS3DVector2(x0, y1)};
            for (int i = 0; i < count; ++i) {
                const cS3DVector2& p = points[i];
                const cS3DVector2& q = points[(i + 1) % count];
                // The hull is on the left of every edge. If all rectangle corners are on the
                // right of one edge, that edge separates them.
                bool allOutside = true;
                for (const cS3DVector2& c : corners) {
                    const double side =
                        static_cast<double>(q.fX - p.fX) * (c.fY - p.fY) - static_cast<double>(q.fY - p.fY) * (c.fX - p.fX);
                    if (side > 0.0) {
                        allOutside = false;
                        break;
                    }
                }
                if (allOutside) {
                    return false;
                }
            }
            return true;
        }
    };

    // -----------------------------------------------------------------------------------------
    // One read of a part of a block. A block needs more than one when the game window is
    // smaller than the block (only when the window is smaller than one tile).
    // -----------------------------------------------------------------------------------------
    struct TileRead
    {
        int x = 0, y = 0;  // top-left of the part inside the block
        int w = 0, h = 0;
    };

    // Splits a width x height block into parts of at most viewportW x viewportH, row by row.
    // Reuses the capacity of `reads`. Empty when the block or the viewport has no size.
    inline void PlanReads(const int width, const int height, const int viewportW, const int viewportH,
                          std::vector<TileRead>& reads)
    {
        reads.clear();
        const int partW = std::min(width, viewportW);
        const int partH = std::min(height, viewportH);
        if (partW <= 0 || partH <= 0) {
            return;
        }
        for (int y = 0; y < height; y += partH) {
            for (int x = 0; x < width; x += partW) {
                reads.push_back({x, y, std::min(partW, width - x), std::min(partH, height - y)});
            }
        }
    }

    // -----------------------------------------------------------------------------------------
    // Blocks: the tiles that one drawn frame gives. The game window holds viewportW / tileSize
    // by viewportH / tileSize whole tiles, so one view move, one draw and one read give all of
    // them. The read area is always blockW x blockH tiles, also when fewer tiles of the block
    // touch the city: the driver then reuses its buffer of the same size.
    // -----------------------------------------------------------------------------------------
    // At most this many tiles per side, and at most kMaxBlockPixels in all. Every tile of a block
    // costs two block buffers of 1 MB (both passes) plus 1 MB in the driver's own buffer, in a
    // 32 bit process: 32 tiles of 512 px are about 96 MB.
    constexpr int kMaxBlockSide = 8;
    constexpr int64_t kMaxBlockPixels = 32ll * 512 * 512;

    struct BlockTile
    {
        int tx = 0, ty = 0;  // the tile in the grid
        int x = 0, y = 0;    // its top-left pixel inside the read area of the block
    };

    struct TileBlock
    {
        int tx = 0, ty = 0;  // the grid tile at the top-left of the read area (can be empty)
        int w = 1, h = 1;    // the read area, in tiles
        std::array<BlockTile, kMaxBlockSide * kMaxBlockSide> tiles{};
        int count = 0;       // tiles to render, row by row
    };

    // Whole tiles the viewport holds per side, at least 1 and at most kMaxBlockSide, together at
    // most kMaxBlockPixels (the longer side gives way).
    inline void BlockSize(const int tileSize, const int viewportW, const int viewportH, int& w, int& h)
    {
        w = tileSize > 0 ? std::clamp(viewportW / tileSize, 1, kMaxBlockSide) : 1;
        h = tileSize > 0 ? std::clamp(viewportH / tileSize, 1, kMaxBlockSide) : 1;
        const int64_t tilePixels = static_cast<int64_t>(tileSize) * tileSize;
        while (w * h > 1 && w * h * tilePixels > kMaxBlockPixels) {
            (w >= h ? w : h) -= 1;
        }
    }

    // Plans the next block of a level and takes its tiles out of `pending` (tilesX * tilesY
    // flags, row by row, non-zero for a tile that waits for its render). The block starts at
    // the first row with a waiting tile, at the leftmost waiting tile of the next blockH rows,
    // and moves down to its first row with a waiting tile. False when no tile waits.
    inline bool NextTileBlock(std::vector<uint8_t>& pending, const int tilesX, const int tilesY, const int tileSize,
                              const int viewportW, const int viewportH, TileBlock& block)
    {
        block.count = 0;
        if (tilesX <= 0 || tilesY <= 0 || pending.size() < static_cast<size_t>(tilesX) * tilesY) {
            return false;
        }
        BlockSize(tileSize, viewportW, viewportH, block.w, block.h);
        // A tile of row ty in the columns [x0, x1) waits.
        const auto rowWaits = [&](const int ty, const int x0, const int x1) {
            const auto row = pending.begin() + static_cast<ptrdiff_t>(ty) * tilesX;
            return std::any_of(row + x0, row + x1, [](const uint8_t p) { return p != 0; });
        };

        int firstRow = 0;
        while (firstRow < tilesY && !rowWaits(firstRow, 0, tilesX)) {
            ++firstRow;
        }
        if (firstRow >= tilesY) {
            return false;
        }
        const int bandEnd = std::min(firstRow + block.h, tilesY);
        int left = tilesX;
        for (int ty = firstRow; ty < bandEnd; ++ty) {
            for (int tx = 0; tx < left; ++tx) {
                if (pending[static_cast<size_t>(ty) * tilesX + tx] != 0) {
                    left = tx;
                    break;
                }
            }
        }
        const int right = std::min(left + block.w, tilesX);
        int top = firstRow;
        while (!rowWaits(top, left, right)) {
            ++top;  // stops inside the band: the leftmost waiting tile is in [left, right)
        }
        block.tx = left;
        block.ty = top;
        for (int ty = top; ty < std::min(top + block.h, tilesY); ++ty) {
            for (int tx = left; tx < right; ++tx) {
                if (pending[static_cast<size_t>(ty) * tilesX + tx] != 0) {
                    pending[static_cast<size_t>(ty) * tilesX + tx] = 0;
                    block.tiles[block.count++] = {tx, ty, (tx - left) * tileSize, (ty - top) * tileSize};
                }
            }
        }
        return true;
    }

    // Puts the tiles of a block back into `pending`, for a new plan after the window changed.
    inline void ReturnTileBlock(std::vector<uint8_t>& pending, const int tilesX, TileBlock& block)
    {
        for (int i = 0; i < block.count; ++i) {
            pending[static_cast<size_t>(block.tiles[i].ty) * tilesX + block.tiles[i].tx] = 1;
        }
        block.count = 0;
    }

    // Copies the w * h block at (srcX, srcY) of a larger RGBA image out into a w * h image.
    inline void CropRgba(const uint8_t* src, const int srcWidth, const int srcX, const int srcY, const int w,
                         const int h, uint8_t* dst)
    {
        for (int y = 0; y < h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * w * 4,
                        src + (static_cast<size_t>(srcY + y) * srcWidth + srcX) * 4, static_cast<size_t>(w) * 4);
        }
    }

    // How many pixels of the w * h block at (x, y) of a larger RGBA image have exactly the key.
    [[nodiscard]] inline size_t CountKeyPixelsIn(const uint8_t* rgba, const int width, const int x, const int y,
                                                 const int w, const int h, const Rgb key)
    {
        size_t count = 0;
        for (int row = 0; row < h; ++row) {
            count += CountKeyPixels(rgba + (static_cast<size_t>(y + row) * width + x) * 4, static_cast<size_t>(w), key);
        }
        return count;
    }

    // The view target that makes the game draw the canvas point `canvasTopLeft` at the screen
    // pixel (screenX, screenY). `canvasTopLeft` must lie on the game's pixel grid (base corner
    // plus whole pixels, as ViewMath::TileGrid gives). The game floors the projected base corner
    // (UpdateCameraPositionParams 0x007cc290): the target aims at the middle of that pixel, so
    // float error cannot move the result to a neighbor pixel.
    [[nodiscard]] inline cS3DVector3 TargetForCanvasAt(const ViewMath::OrthoProjection& projection,
                                                       const cS3DVector2& canvasTopLeft, const int screenX,
                                                       const int screenY, const int viewportW, const int viewportH)
    {
        // screen = canvas + floor(viewport / 2 + base - target) - base, see docs/re-notes/viewmath.md.
        const cS3DVector2 targetCanvas{canvasTopLeft.fX + static_cast<float>(viewportW) * 0.5f - 0.5f - static_cast<float>(screenX),
                                       canvasTopLeft.fY + static_cast<float>(viewportH) * 0.5f - 0.5f - static_cast<float>(screenY)};
        return projection.CanvasToGround(targetCanvas, 0.0f);
    }
}
