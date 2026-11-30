// SPDX-License-Identifier: MPL-2.0

/**
 * @file InteractionCursors.h
 * @brief Cached native cursors for map interactions.
 */
#pragma once

#include <windows.h>

#include <array>
#include <cstddef>

namespace mwg::activex
{
    /// Thread-safe, lazily initialized 32x32 monochrome cursors. Returned handles
    /// are borrowed and remain valid until this module unloads; do not destroy them.
    /// Uses shared system cursors on creation failure; returns null if those fail too.
    class InteractionCursors final
    {
    public:
        [[nodiscard]] static HCURSOR Pan() noexcept
        {
            static const Cursor cursor(kOpenHand, 10, 2, 32649);
            return cursor.Get();
        }

        [[nodiscard]] static HCURSOR PanDragging() noexcept
        {
            static const Cursor cursor(kClosedHand, 14, 14, 32649);
            return cursor.Get();
        }

        [[nodiscard]] static HCURSOR ZoomIn() noexcept
        {
            static const Cursor cursor(kZoomIn, 10, 10, 32515);
            return cursor.Get();
        }

        [[nodiscard]] static HCURSOR ZoomOut() noexcept
        {
            static const Cursor cursor(kZoomOut, 10, 10, 32515);
            return cursor.Get();
        }

    private:
        using Artwork = std::array<const char*, 32>;

        // '#' is black, 'o' is white, and spaces are transparent.
        inline static constexpr Artwork kOpenHand = {
            "          ###",
            "         #ooo#",
            "         #ooo#",
            "         #ooo#  ###",
            "         #ooo# #ooo#  ###",
            "         #ooo# #ooo# #ooo#",
            "    ###  #ooo# #ooo# #ooo#  ###",
            "   #ooo# #ooo# #ooo# #ooo# #ooo#",
            "   #ooo# #ooo###ooo###ooo###ooo#",
            "   #ooo###ooooooooooooooooooooo#",
            "   #ooooooooooooooooooooooooooo#",
            "   #ooooooooooooooooooooooooooo#",
            "   #ooooooooooooooooooooooooooo#",
            "   #ooooooooooooooooooooooooooo#",
            "   #ooooooooooooooooooooooooooo#",
            "    #oooooooooooooooooooooooooo#",
            "    #ooooooooooooooooooooooooo#",
            "     #oooooooooooooooooooooooo#",
            "      #oooooooooooooooooooooo#",
            "       #oooooooooooooooooooo#",
            "        #oooooooooooooooooo#",
            "         #oooooooooooooooo#",
            "         #oooooooooooooooo#",
            "         #oooooooooooooooo#",
            "          ################"
        };

        inline static constexpr Artwork kClosedHand = {
            "          ############",
            "        ##oooooooooooo##",
            "       #ooo##ooo##ooo##o#",
            "      #ooo#oo#o#oo#o#oo#o#",
            "     #ooo#ooo#o#oo#o#oo#o#",
            "     #ooo#ooo#o#oo#o#oo#o#",
            "    #oooo#ooo#o#oo#o#oo#o#",
            "    #ooooo###ooo##ooo##oo#",
            "   #ooooooooooooooooooooo#",
            "  #oooooo######oooooooooo#",
            " #oooooo#oooooo#ooooooooo#",
            " #ooooo#oooooooo#oooooooo#",
            " #ooooo#oooooooo#oooooooo#",
            " #oooooo#oooooo#oooooooo#",
            "  #oooooo######ooooooooo#",
            "   #ooooooooooooooooooo#",
            "    #oooooooooooooooooo#",
            "     #oooooooooooooooo#",
            "      #oooooooooooooo#",
            "       #oooooooooooo#",
            "       #oooooooooooo#",
            "        ############"
        };

        inline static constexpr Artwork kZoomIn = {
            "       #######",
            "     ##ooooooo##",
            "    #ooooooooooo#",
            "   #ooooooooooooo#",
            "  #ooooooooooooooo#",
            " #oooooooo#oooooooo#",
            " #oooooooo#oooooooo#",
            "#ooooooooo#ooooooooo#",
            "#ooooooooo#ooooooooo#",
            "#ooooo#########ooooo#",
            "#ooooooooo#ooooooooo#",
            "#ooooooooo#ooooooooo#",
            " #oooooooo#oooooooo#",
            " #oooooooo#oooooooo#",
            "  #ooooooooooooooo#",
            "   #ooooooooooooo#",
            "    #ooooooooooo###",
            "     ##ooooooo##oo##",
            "       ####### #ooo##",
            "                #ooo##",
            "                 #ooo##",
            "                  #ooo##",
            "                   #ooo##",
            "                    #ooo##",
            "                     #ooo#",
            "                      ###"
        };

        inline static constexpr Artwork kZoomOut = {
            "       #######",
            "     ##ooooooo##",
            "    #ooooooooooo#",
            "   #ooooooooooooo#",
            "  #ooooooooooooooo#",
            " #ooooooooooooooooo#",
            " #ooooooooooooooooo#",
            "#ooooooooooooooooooo#",
            "#ooooooooooooooooooo#",
            "#ooooo#########ooooo#",
            "#ooooooooooooooooooo#",
            "#ooooooooooooooooooo#",
            " #ooooooooooooooooo#",
            " #ooooooooooooooooo#",
            "  #ooooooooooooooo#",
            "   #ooooooooooooo#",
            "    #ooooooooooo###",
            "     ##ooooooo##oo##",
            "       ####### #ooo##",
            "                #ooo##",
            "                 #ooo##",
            "                  #ooo##",
            "                   #ooo##",
            "                    #ooo##",
            "                     #ooo#",
            "                      ###"
        };

        class Cursor final
        {
        public:
            Cursor(const Artwork& artwork, int hotX, int hotY, WORD fallback) noexcept
            {
                std::array<BYTE, 128> andMask{};
                std::array<BYTE, 128> xorMask{};
                andMask.fill(0xff);
                for (std::size_t y = 0; y < artwork.size() && artwork[y] != nullptr; ++y)
                {
                    for (std::size_t x = 0; x < 32 && artwork[y][x] != '\0'; ++x)
                    {
                        const char pixel = artwork[y][x];
                        if (pixel == '#' || pixel == 'o')
                        {
                            const std::size_t index = y * 4 + x / 8;
                            const BYTE bit = static_cast<BYTE>(0x80u >> (x % 8));
                            andMask[index] = static_cast<BYTE>(andMask[index] & ~bit);
                            if (pixel == 'o')
                            {
                                xorMask[index] = static_cast<BYTE>(xorMask[index] | bit);
                            }
                        }
                    }
                }

                _handle = CreateCursor(nullptr, hotX, hotY, 32, 32, andMask.data(), xorMask.data());
                _owned = _handle != nullptr;
                if (!_handle)
                {
                    // IDC_HAND and IDC_CROSS, independent of the UNICODE setting.
                    _handle = LoadCursorW(nullptr, MAKEINTRESOURCEW(fallback));
                    if (!_handle)
                    {
                        _handle = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
                    }
                }
            }

            ~Cursor() noexcept
            {
                if (_owned)
                {
                    DestroyCursor(_handle);
                }
            }

            Cursor(const Cursor&) = delete;
            Cursor& operator=(const Cursor&) = delete;

            [[nodiscard]] HCURSOR Get() const noexcept { return _handle; }

        private:
            HCURSOR _handle = nullptr;
            bool _owned = false;
        };
    };
}
