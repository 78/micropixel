// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <expected>

namespace micropixel::platform::candis {

// Wire format of the Candis Dock descriptor, offsets 0x00..0x85 of EEPROM 0x50. Kept
// free of ESP-IDF so the decoding can be checked on the host.
namespace dock_descriptor {

inline constexpr size_t kBytes = 134U;
inline constexpr uint16_t kVendorId = 0xca4eU;
inline constexpr uint8_t kBoardType = 0x31U;
inline constexpr uint16_t kProductId = 0x0002U;
inline constexpr uint16_t kRevision11 = 0x0101U;
inline constexpr uint16_t kRevision12 = 0x0102U;
inline constexpr uint16_t kSwCompatibility = 0x0100U;
inline constexpr uint16_t kParameterVersion = 0x0001U;
// The three checksummed regions; each is followed by its CRC, low byte first.
inline constexpr size_t kIdentityRegion = 0x34U;
inline constexpr size_t kManufacturingOffset = 0x36U;
inline constexpr size_t kManufacturingRegion = 8U;
inline constexpr size_t kParameterOffset = 0x40U;
inline constexpr size_t kParameterRegion = 0x44U;
inline constexpr uint16_t kMaxParameterLength = 64U;

// CRC-16/MODBUS: polynomial 0xA001 reflected, start 0xFFFF, result not inverted.
[[nodiscard]] constexpr uint16_t Checksum(const uint8_t* bytes, size_t length) {
    uint16_t crc = 0xffffU;
    for (size_t index = 0U; index < length; ++index) {
        crc = static_cast<uint16_t>(crc ^ bytes[index]);
        for (uint8_t bit = 0U; bit < 8U; ++bit) {
            crc = static_cast<uint16_t>((crc >> 1U) ^ ((crc & 1U) != 0U ? 0xa001U : 0U));
        }
    }
    return crc;
}

[[nodiscard]] constexpr uint16_t Le16(const uint8_t* bytes) {
    return static_cast<uint16_t>(static_cast<uint16_t>(bytes[0]) | static_cast<uint16_t>(bytes[1]) << 8U);
}

[[nodiscard]] constexpr uint32_t Le32(const uint8_t* bytes) {
    return static_cast<uint32_t>(Le16(bytes)) | static_cast<uint32_t>(Le16(bytes + 2U)) << 16U;
}

// True when the checksum stored right after `length` bytes matches those bytes.
[[nodiscard]] constexpr bool ChecksumMatches(const uint8_t* bytes, size_t length) {
    return Checksum(bytes, length) == Le16(bytes + length);
}

// True when every byte is 0xFF or every byte is 0x00: an EEPROM nobody has written.
[[nodiscard]] constexpr bool IsBlankImage(const uint8_t* image, size_t length) {
    if (image == nullptr || length == 0U || (image[0] != 0xffU && image[0] != 0x00U)) {
        return false;
    }
    for (size_t index = 1U; index < length; ++index) {
        if (image[index] != image[0]) {
            return false;
        }
    }
    return true;
}

}  // namespace dock_descriptor

struct DockIdentity final {
    uint16_t hardware_revision{};
    uint32_t serial_number{};
    std::array<char, 33U> name{};
};

// The identity fields of any expansion descriptor, as written. The module seats of
// the Dock use the same wire format as the Dock itself.
struct ExpansionIdentity final {
    uint16_t vendor{};
    uint8_t board_type{};
    uint16_t product{};
    uint16_t hardware_revision{};
    uint16_t software_compatibility{};
    uint32_t serial_number{};
    std::array<char, 33U> name{};
};

// Why a Dock could not be used. Each case is reported separately: they mean different
// things to someone debugging an assembled unit.
enum class DockProbe : uint8_t {
    kIdentified,
    // NACK at 0x50: nothing on the expansion connector answers.
    kNoResponse,
    // The bus did not complete the transaction: the rail is still rising, or a device
    // holds SCL or SDA.
    kTimeout,
    // Something answered, but not with a descriptor image.
    kInvalidResponse,
    // A descriptor with a bad CRC or an identity this firmware does not support.
    kDescriptorError,
};

[[nodiscard]] constexpr const char* Describe(DockProbe probe) {
    switch (probe) {
        case DockProbe::kIdentified:
            return "identified";
        case DockProbe::kNoResponse:
            return "no response (NACK)";
        case DockProbe::kTimeout:
            return "timeout";
        case DockProbe::kInvalidResponse:
            return "invalid response";
        case DockProbe::kDescriptorError:
            return "descriptor error";
    }
    return "unknown";
}

// Checks the wire format only: size and magic, the three checksums, then the parameter
// length. The identity comes back as written; whether it names a board this firmware
// knows is for the caller to decide.
[[nodiscard]] constexpr std::expected<ExpansionIdentity, DockProbe> DecodeExpansionDescriptor(const uint8_t* image,
                                                                                              size_t length) {
    namespace wire = dock_descriptor;
    if (image == nullptr || length != wire::kBytes || image[0] != 'E' || image[1] != 'S' || image[2] != 'P') {
        return std::unexpected(DockProbe::kInvalidResponse);
    }
    // The fields are only trusted behind valid checksums.
    if (!wire::ChecksumMatches(image, wire::kIdentityRegion) ||
        !wire::ChecksumMatches(image + wire::kManufacturingOffset, wire::kManufacturingRegion) ||
        !wire::ChecksumMatches(image + wire::kParameterOffset, wire::kParameterRegion)) {
        return std::unexpected(DockProbe::kDescriptorError);
    }
    if (wire::Le16(image + 0x42U) > wire::kMaxParameterLength) {
        return std::unexpected(DockProbe::kDescriptorError);
    }
    ExpansionIdentity identity{};
    identity.board_type = image[3U];
    identity.product = wire::Le16(image + 0x04U);
    identity.hardware_revision = wire::Le16(image + 0x06U);
    identity.software_compatibility = wire::Le16(image + 0x08U);
    identity.vendor = wire::Le16(image + 0x0aU);
    identity.serial_number = wire::Le32(image + 0x10U);
    for (size_t index = 0U; index < identity.name.size() - 1U; ++index) {
        identity.name[index] = static_cast<char>(image[0x14U + index]);
    }
    return identity;
}

// Validates the Dock descriptor in the order of the format specification: size and
// magic, the three checksums, then the fields and the supported identity.
[[nodiscard]] constexpr std::expected<DockIdentity, DockProbe> DecodeDockDescriptor(const uint8_t* image,
                                                                                    size_t length) {
    namespace wire = dock_descriptor;
    const std::expected<ExpansionIdentity, DockProbe> decoded = DecodeExpansionDescriptor(image, length);
    if (!decoded.has_value()) {
        return std::unexpected(decoded.error());
    }
    const ExpansionIdentity& fields = *decoded;
    const uint16_t parameter_version = wire::Le16(image + 0x40U);
    // Board flags may only use bit 0 and the following reserved bytes must be zero.
    const bool flags_clean = image[0x0cU] <= 1U && image[0x0dU] == 0U && image[0x0eU] == 0U && image[0x0fU] == 0U;
    const bool supported =
        flags_clean && fields.vendor == wire::kVendorId && fields.software_compatibility == wire::kSwCompatibility &&
        parameter_version == wire::kParameterVersion && fields.board_type == wire::kBoardType &&
        fields.product == wire::kProductId &&
        (fields.hardware_revision == wire::kRevision11 || fields.hardware_revision == wire::kRevision12);
    if (!supported) {
        return std::unexpected(DockProbe::kDescriptorError);
    }
    DockIdentity identity{};
    identity.hardware_revision = fields.hardware_revision;
    identity.serial_number = fields.serial_number;
    identity.name = fields.name;
    return identity;
}

}  // namespace micropixel::platform::candis
