// SPDX-License-Identifier: Apache-2.0
// Candis Dock descriptor decoder: the CRC-16/MODBUS check value, a valid image of each
// supported hardware revision, and every rejection in the order the decoder applies them.
#include <array>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <string_view>

#include "platform/boards/candis/dock_descriptor.hpp"

namespace {

namespace board = micropixel::platform::candis;
namespace wire = micropixel::platform::candis::dock_descriptor;

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

void Put16(uint8_t* bytes, uint16_t value) {
    bytes[0] = static_cast<uint8_t>(value);
    bytes[1] = static_cast<uint8_t>(value >> 8U);
}

// An image that passes every check, with both checksums recomputed last.
std::array<uint8_t, wire::kBytes> MakeDescriptor(uint16_t revision) {
    std::array<uint8_t, wire::kBytes> image{};
    image[0] = 'E';
    image[1] = 'S';
    image[2] = 'P';
    image[3] = wire::kBoardType;
    Put16(image.data() + 0x04U, wire::kProductId);
    Put16(image.data() + 0x06U, revision);
    Put16(image.data() + 0x08U, wire::kSwCompatibility);
    Put16(image.data() + 0x0aU, wire::kVendorId);
    image[0x0cU] = 1U;
    for (uint8_t index = 0U; index < 4U; ++index) {
        image[0x10U + index] = static_cast<uint8_t>(0x78U + index);
    }
    const char name[] = "Candis Dock";
    for (size_t index = 0U; index < sizeof(name); ++index) {
        image[0x14U + index] = static_cast<uint8_t>(name[index]);
    }
    for (uint8_t index = 0U; index < wire::kManufacturingRegion; ++index) {
        image[wire::kManufacturingOffset + index] = static_cast<uint8_t>(index * 3U);
    }
    Put16(image.data() + wire::kParameterOffset, wire::kParameterVersion);
    Put16(image.data() + wire::kParameterOffset + 2U, 7U);
    Put16(image.data() + wire::kIdentityRegion, wire::Checksum(image.data(), wire::kIdentityRegion));
    Put16(image.data() + wire::kManufacturingOffset + wire::kManufacturingRegion,
          wire::Checksum(image.data() + wire::kManufacturingOffset, wire::kManufacturingRegion));
    Put16(image.data() + wire::kParameterOffset + wire::kParameterRegion,
          wire::Checksum(image.data() + wire::kParameterOffset, wire::kParameterRegion));
    return image;
}

board::DockProbe Probe(const std::array<uint8_t, wire::kBytes>& image) {
    const auto decoded = board::DecodeDockDescriptor(image.data(), image.size());
    return decoded ? board::DockProbe::kIdentified : decoded.error();
}

// Every image that differs from a valid one is rejected as a descriptor error; only
// the size and the magic make it an invalid response.
void CheckRejected(std::array<uint8_t, wire::kBytes> image, board::DockProbe expected, const char* what) {
    Check(Probe(image) == expected, what);
}

}  // namespace

int main() {
    // CRC-16/MODBUS check value from the specification.
    const uint8_t digits[] = "123456789";
    Check(wire::Checksum(digits, 9U) == 0x4b37U, "CRC-16/MODBUS check value");

    for (const uint16_t revision : {wire::kRevision11, wire::kRevision12}) {
        const auto image = MakeDescriptor(revision);
        const auto decoded = board::DecodeDockDescriptor(image.data(), image.size());
        Check(decoded.has_value(), "valid descriptor decodes");
        Check(decoded && decoded->hardware_revision == revision, "hardware revision");
        Check(decoded && decoded->serial_number == 0x7b7a7978U, "serial number is little-endian");
        Check(decoded && decoded->name[0] == 'C' && decoded->name[11] == '\0' && decoded->name[32] == '\0',
              "name is copied and terminated");
    }

    auto image = MakeDescriptor(wire::kRevision11);
    Check(board::DecodeDockDescriptor(image.data(), image.size() - 1U).error() == board::DockProbe::kInvalidResponse,
          "wrong length is an invalid response");
    Check(board::DecodeDockDescriptor(nullptr, image.size()).error() == board::DockProbe::kInvalidResponse,
          "no image is an invalid response");
    image[1] = 'X';
    CheckRejected(image, board::DockProbe::kInvalidResponse, "wrong magic is an invalid response");

    image = MakeDescriptor(wire::kRevision11);
    image[0x20U] ^= 0x01U;
    CheckRejected(image, board::DockProbe::kDescriptorError, "identity checksum mismatch");
    image = MakeDescriptor(wire::kRevision11);
    image[wire::kManufacturingOffset + 2U] ^= 0x80U;
    CheckRejected(image, board::DockProbe::kDescriptorError, "manufacturing checksum mismatch");
    image = MakeDescriptor(wire::kRevision11);
    image[wire::kParameterOffset + 0x10U] ^= 0x01U;
    CheckRejected(image, board::DockProbe::kDescriptorError, "parameter checksum mismatch");

    image = MakeDescriptor(0x0103U);
    CheckRejected(image, board::DockProbe::kDescriptorError, "unknown hardware revision");
    image = MakeDescriptor(wire::kRevision11);
    image[0x0aU] ^= 0xffU;
    CheckRejected(image, board::DockProbe::kDescriptorError, "other vendor");
    image = MakeDescriptor(wire::kRevision11);
    image[0x0cU] = 2U;
    CheckRejected(image, board::DockProbe::kDescriptorError, "unknown board flag");
    image = MakeDescriptor(wire::kRevision11);
    image[0x0eU] = 1U;
    CheckRejected(image, board::DockProbe::kDescriptorError, "reserved byte in use");
    image = MakeDescriptor(wire::kRevision11);
    Put16(image.data() + wire::kParameterOffset + 2U, wire::kMaxParameterLength + 1U);
    Put16(image.data() + wire::kParameterOffset + wire::kParameterRegion,
          wire::Checksum(image.data() + wire::kParameterOffset, wire::kParameterRegion));
    CheckRejected(image, board::DockProbe::kDescriptorError, "parameter longer than the limit");

    Check(std::string_view(board::Describe(board::DockProbe::kDescriptorError)) == "descriptor error",
          "probe descriptions name the case");

    // A module seat uses the same wire format with its own identity. The format-only
    // decoder accepts it and reports the fields as written.
    image = MakeDescriptor(wire::kRevision11);
    image[3] = 0x77U;                      // board type: a module, not the Dock
    Put16(image.data() + 0x04U, 0x1234U);  // product
    Put16(image.data() + 0x06U, 0x0007U);  // hardware revision
    Put16(image.data() + 0x0aU, 0xbeefU);  // vendor
    Put16(image.data() + wire::kIdentityRegion, wire::Checksum(image.data(), wire::kIdentityRegion));
    const auto module = board::DecodeExpansionDescriptor(image.data(), image.size());
    Check(module.has_value(), "module descriptor decodes as written");
    Check(module && module->board_type == 0x77U && module->product == 0x1234U && module->hardware_revision == 0x0007U &&
              module->vendor == 0xbeefU,
          "module identity fields");
    Check(module && module->name[0] == 'C', "module name");
    Check(board::DecodeDockDescriptor(image.data(), image.size()).error() == board::DockProbe::kDescriptorError,
          "a module descriptor does not identify a Dock");
    Check(
        board::DecodeExpansionDescriptor(image.data(), image.size() - 1U).error() == board::DockProbe::kInvalidResponse,
        "module descriptor with the wrong length");

    // Blank EEPROM contents: neither all-ones nor all-zero is a descriptor.
    std::array<uint8_t, wire::kBytes> blank{};
    blank.fill(0xffU);
    Check(wire::IsBlankImage(blank.data(), blank.size()), "all-ones image is blank");
    blank.fill(0x00U);
    Check(wire::IsBlankImage(blank.data(), blank.size()), "all-zero image is blank");
    Check(!wire::IsBlankImage(blank.data(), 0U), "empty image is not a readable blank");
    blank[7] = 0x01U;
    Check(!wire::IsBlankImage(blank.data(), blank.size()), "mixed image is not blank");
    const auto valid = MakeDescriptor(wire::kRevision11);
    Check(!wire::IsBlankImage(valid.data(), valid.size()), "a descriptor is not blank");
    Check(board::DecodeExpansionDescriptor(blank.data(), blank.size()).error() == board::DockProbe::kInvalidResponse,
          "a blank image has no magic");

    if (failures != 0) {
        std::printf("%d dock descriptor checks failed\n", failures);
        return 1;
    }
    std::printf("Dock descriptor decoder tests passed\n");
    return 0;
}
