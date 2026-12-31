//
// AirPodsDesktop - AirPods Desktop User Experience Enhancement Program.
// Copyright (C) 2021-2022 SpriteOvO
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwctype>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>

namespace Core::Aap {

enum class EarStatus : uint8_t {
    InEar = 0x00,
    OutOfEar = 0x01,
    InCase = 0x02,
    Disconnected = 0x03,
    Unknown = 0xFF,
};

struct EarDetectionReading {
    EarStatus primary{EarStatus::Unknown};
    EarStatus secondary{EarStatus::Unknown};

    bool operator==(const EarDetectionReading &) const = default;
};

// Parses AAP ear-detection notification packets: `04 00 04 00 06 00 <primary> <secondary>`.
inline std::optional<EarDetectionReading>
ParseEarDetectionPacket(std::span<const uint8_t> data) noexcept
{
    if (data.size() < 8 || data[0] != 0x04 || data[1] != 0x00 || data[2] != 0x04 ||
        data[3] != 0x00 || data[4] != 0x06 || data[5] != 0x00)
    {
        return std::nullopt;
    }

    if (data[6] > 0x03 || data[7] > 0x03) {
        return std::nullopt;
    }

    return EarDetectionReading{
        static_cast<EarStatus>(data[6]), static_cast<EarStatus>(data[7])};
}

// Strictly extracts a 48-bit Bluetooth address from Windows PnP instance/interface paths.
// Accepts only delimited `<&|_><12 hex>_C00000000` (last occurrence) or `DEV_<12 hex><\|#|end>`.
inline std::optional<uint64_t> ExtractBluetoothAddressFromPath(std::wstring_view text) noexcept
{
    constexpr size_t kAddressHexDigits = 12;
    constexpr std::wstring_view kSuffix = L"_C00000000";
    constexpr std::wstring_view kDevPrefix = L"DEV_";

    const auto toUpper = [](wchar_t ch) noexcept {
        return static_cast<wchar_t>(std::towupper(ch));
    };
    const auto isHex = [](wchar_t ch) noexcept {
        return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') ||
               (ch >= L'A' && ch <= L'F');
    };
    const auto eqInsensitive = [&](std::wstring_view a, std::wstring_view b) noexcept {
        if (a.size() != b.size()) {
            return false;
        }
        for (size_t i = 0; i < a.size(); ++i) {
            if (toUpper(a[i]) != toUpper(b[i])) {
                return false;
            }
        }
        return true;
    };
    const auto parseHex12 = [&](std::wstring_view token) noexcept -> std::optional<uint64_t> {
        if (token.size() != kAddressHexDigits || !std::all_of(token.begin(), token.end(), isHex)) {
            return std::nullopt;
        }
        uint64_t value = 0;
        for (wchar_t ch : token) {
            const auto digit = ch <= L'9' ? static_cast<uint64_t>(ch - L'0')
                                          : static_cast<uint64_t>(toUpper(ch) - L'A' + 10);
            value = (value << 4) | digit;
        }
        return value != 0 ? std::optional{value} : std::nullopt;
    };

    if (text.size() >= kAddressHexDigits + kSuffix.size() + 1) {
        for (size_t pos = text.size() - kSuffix.size() + 1; pos-- > 0;) {
            if (!eqInsensitive(text.substr(pos, kSuffix.size()), kSuffix)) {
                continue;
            }
            if (pos >= kAddressHexDigits + 1) {
                const wchar_t leftDelim = text[pos - kAddressHexDigits - 1];
                if (leftDelim == L'&' || leftDelim == L'_') {
                    if (auto addr = parseHex12(text.substr(pos - kAddressHexDigits, kAddressHexDigits)))
                    {
                        return addr;
                    }
                }
            }
        }
    }

    if (text.size() >= kDevPrefix.size() + kAddressHexDigits) {
        for (size_t pos = 0; pos + kDevPrefix.size() + kAddressHexDigits <= text.size(); ++pos) {
            if (!eqInsensitive(text.substr(pos, kDevPrefix.size()), kDevPrefix)) {
                continue;
            }
            const size_t after = pos + kDevPrefix.size() + kAddressHexDigits;
            if (after == text.size() || text[after] == L'\\' || text[after] == L'#') {
                if (auto addr = parseHex12(text.substr(pos + kDevPrefix.size(), kAddressHexDigits)))
                {
                    return addr;
                }
            }
        }
    }

    return std::nullopt;
}

class EarMonitor final
{
public:
    using OnReadingFn = std::function<void(EarDetectionReading)>;
    using OnDisconnectedFn = std::function<void()>;

    EarMonitor();
    ~EarMonitor();

    EarMonitor(const EarMonitor &) = delete;
    EarMonitor &operator=(const EarMonitor &) = delete;

    void SetCallbacks(OnReadingFn onReading, OnDisconnectedFn onDisconnected);
    void Start(uint64_t bluetoothAddress);
    void Stop();
    bool IsRunning() const;

private:
    std::mutex _mutex;
    OnReadingFn _onReading;
    OnDisconnectedFn _onDisconnected;
    std::atomic<bool> _running{false};
    void *_stopEvent{nullptr};
    std::jthread _worker;
};

} // namespace Core::Aap
