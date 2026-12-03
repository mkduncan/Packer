// Statically populated capability registry (Section 16). The table is built
// from an explicit, compile-time list of modules (registry.cpp) so that no
// registration depends on static-initialization order or on the linker
// keeping otherwise-unreferenced objects. The GUI and CLI derive every list
// of algorithms from this registry.
#pragma once

#include "registry/method.hpp"

#include <span>
#include <string_view>
#include <vector>

namespace packer {

enum class Availability : std::uint8_t {
    available,        // compiled and usable
    not_compiled,     // known method, not built into this binary
    excluded_license, // not built because of the distribution's license policy
};

std::string_view availability_name(Availability a) noexcept;

struct MethodEntry {
    MethodInfo info;
    Availability availability = Availability::available;
    std::string_view unavailable_reason;
    const BlockMethod* block = nullptr;         // codecs and filters
    const StreamTransform* transform = nullptr; // stream transforms
};

// Non-method capabilities (detectors, chunkers, integrity, dictionary
// trainers, archive readers/writers, parsers) for machine-readable reporting.
enum class CapabilityKind : std::uint8_t {
    encoder,
    decoder,
    precompressor,
    transform,
    parser,
    detector,
    dictionary_trainer,
    chunker,
    integrity,
    archive_reader,
    archive_writer,
};
std::string_view capability_kind_name(CapabilityKind k) noexcept;

struct Capability {
    CapabilityKind kind;
    std::string_view name;
    std::string_view version;
    std::string_view detail;
    bool available = true;
};

class Registry {
public:
    static const Registry& instance();

    [[nodiscard]] std::span<const MethodEntry> methods() const noexcept { return methods_; }
    [[nodiscard]] const MethodEntry* find(std::uint16_t id) const noexcept;
    [[nodiscard]] const MethodEntry* find(std::string_view key) const noexcept;
    [[nodiscard]] const BlockMethod* block_method(std::uint16_t id) const noexcept;
    [[nodiscard]] const StreamTransform* transform(std::uint16_t id) const noexcept;
    // True when a decoder for (id, version) is compiled into this binary.
    [[nodiscard]] bool can_decode(std::uint16_t id, std::uint16_t version) const noexcept;
    [[nodiscard]] std::vector<Capability> capabilities() const;

    void add(MethodEntry e) { methods_.push_back(e); }

private:
    Registry() = default;
    std::vector<MethodEntry> methods_;
};

} // namespace packer
