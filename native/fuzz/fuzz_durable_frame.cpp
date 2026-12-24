// SPDX-License-Identifier: proprietary
// Fuzz target: the durable order-event frame codec of durable_frame_codec.hpp (decode_order_event_frame, peek_frame_key_id, encode_order_event_frame,
// decode_audit_record through it).
//
// Input: byte 0 selects what to tamper with, the rest is the frame as it would be read from a WAL.
//
// Properties:
//  - decoding arbitrary bytes never reads out of bounds or crashes, returns one of the six statuses, and reports a frame size of 0 or the fixed frame size;
//    peek_frame_key_id agrees with the key id of an Ok decode and refuses a header that is too short;
//  - the bytes as they stand almost never carry a valid MAC, so a second pass REPAIRS the MAC (recomputed over everything before it with the target's own
//    fixed key) and decodes again: what that reaches is the part of the decoder behind the MAC check;
//  - a frame that decodes Ok re-encodes (with the decoded fields) to a frame that decodes Ok to the same fields;
//  - a valid frame is rejected after ANY single-bit change (the position and bit come from the input) and when cut short at any length.
#include <hengyuan/durable_frame_codec.hpp>
#include <hengyuan/sha256.hpp>

#include "fuzz_check.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace {

std::array<std::byte, 32> make_key() {
    std::array<std::byte, 32> key{};
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(0xA0 + i);
    return key;
}

const std::array<std::byte, 32> kKey = make_key();

bool same_record(const hy::AuditRecord& a, const hy::AuditRecord& b) {
    std::array<std::byte, hy::kAuditRecordWireSize> wire_a{};
    std::array<std::byte, hy::kAuditRecordWireSize> wire_b{};
    hy::encode_audit_record(std::span<std::byte, hy::kAuditRecordWireSize>(wire_a), a);
    hy::encode_audit_record(std::span<std::byte, hy::kAuditRecordWireSize>(wire_b), b);
    return wire_a == wire_b;
}

bool same_frame(const hy::DecodedOrderFrame& a, const hy::DecodedOrderFrame& b) {
    // record_type is not compared: the decoder accepts any legal record type, the encoder only ever writes an OrderEvent (checked separately). Neither is the MAC: the decoder
    // terminates the two text fields in place (the last byte of the order id and of the message), which the original MAC did not cover.
    return a.format_version == b.format_version && a.key_id == b.key_id && a.sequence_number == b.sequence_number &&
           a.time_kind == b.time_kind && a.recorded_utc_ms == b.recorded_utc_ms && same_record(a.record, b.record) && a.prev_mac == b.prev_mac;
}

// What an Ok decode may hold, from the documented bounds (not from the codec's own predicates): v5 admits event types up to 21 and states up to 11, v6
// event types up to 31 and states up to 12; the execution mode, the time kind and the side are 0 or 1.
void check_ranges(const hy::DecodedOrderFrame& frame) {
    FUZZ_CHECK(frame.format_version == 5 || frame.format_version == 6);
    FUZZ_CHECK(static_cast<std::uint8_t>(frame.time_kind) <= 1);
    FUZZ_CHECK(static_cast<std::uint8_t>(frame.record.mode) <= 1);
    FUZZ_CHECK(static_cast<std::uint8_t>(frame.record.side) <= 1);
    FUZZ_CHECK(static_cast<std::uint8_t>(frame.record.event_type) <= (frame.format_version == 5 ? 21 : 31));
    FUZZ_CHECK(static_cast<std::uint8_t>(frame.record.resulting_state) <= (frame.format_version == 5 ? 11 : 12));
    FUZZ_CHECK(frame.record.client_order_id[hy::kClientOrderIdLen] == '\0');
    FUZZ_CHECK(frame.record.detail_msg[sizeof(frame.record.detail_msg) - 1] == '\0');
}

hy::FrameDecodeStatus decode(const std::vector<std::byte>& bytes, std::size_t length, hy::DecodedOrderFrame& out, std::size_t& frame_size) {
    return hy::decode_order_event_frame(std::span<const std::byte>(bytes.data(), length), std::span<const std::byte>(kKey), out, frame_size);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) return 0;
    const std::uint8_t selector = data[0];
    std::vector<std::byte> frame(size - 1);
    if (size > 1) std::memcpy(frame.data(), data + 1, size - 1);

    // 1. The bytes as they stand.
    hy::DecodedOrderFrame decoded{};
    std::size_t frame_size = 99;
    const auto status = decode(frame, frame.size(), decoded, frame_size);
    FUZZ_CHECK(static_cast<std::uint8_t>(status) <= static_cast<std::uint8_t>(hy::FrameDecodeStatus::ChecksumMismatch));
    FUZZ_CHECK(frame_size == 0 || frame_size == hy::kOrderEventFrameSize);
    std::uint32_t peeked = 0;
    const bool can_peek = hy::peek_frame_key_id(std::span<const std::byte>(frame), peeked);
    FUZZ_CHECK(can_peek == (frame.size() >= 6));
    if (status == hy::FrameDecodeStatus::Ok) {
        FUZZ_CHECK(frame.size() >= hy::kOrderEventFrameSize && frame_size == hy::kOrderEventFrameSize);
        FUZZ_CHECK(can_peek && peeked == decoded.key_id);
        check_ranges(decoded);
    }
    if (status == hy::FrameDecodeStatus::Truncated) FUZZ_CHECK(frame.size() < hy::kOrderEventFrameSize);

    // 2. The MAC repaired, so that the decoder gets past its last check.
    if (frame.size() < hy::kOrderEventFrameSize) return 0;
    std::vector<std::byte> repaired(frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(hy::kOrderEventFrameSize));
    const std::size_t content = hy::kOrderEventFrameSize - hy::kMacLen;
    const auto mac = hy::crypto::hmac_sha256(std::span<const std::byte>(kKey), std::span<const std::byte>(repaired.data(), content));
    std::memcpy(repaired.data() + content, mac.bytes.data(), hy::kMacLen);

    hy::DecodedOrderFrame first{};
    std::size_t first_size = 0;
    const auto first_status = decode(repaired, repaired.size(), first, first_size);
    FUZZ_CHECK(first_status != hy::FrameDecodeStatus::ChecksumMismatch);  // the MAC was just computed over exactly these bytes
    if (first_status != hy::FrameDecodeStatus::Ok) return 0;
    FUZZ_CHECK(first_size == hy::kOrderEventFrameSize);
    check_ranges(first);

    // 3. Re-encoding what was decoded gives a frame that decodes to the same thing.
    std::vector<std::byte> again(hy::kOrderEventFrameSize);
    const std::size_t written = hy::encode_order_event_frame(std::span<std::byte>(again), first.key_id, first.sequence_number, first.time_kind,
                                                             first.recorded_utc_ms, first.record, std::span<const std::byte, hy::kMacLen>(first.prev_mac),
                                                             std::span<const std::byte>(kKey), first.format_version);
    FUZZ_CHECK(written == hy::kOrderEventFrameSize);
    hy::DecodedOrderFrame second{};
    std::size_t second_size = 0;
    FUZZ_CHECK(decode(again, again.size(), second, second_size) == hy::FrameDecodeStatus::Ok);
    FUZZ_CHECK(same_frame(first, second));
    FUZZ_CHECK(second.record_type == hy::DurableRecordType::OrderEvent);

    // 4. Any single-bit change of a valid frame is refused; so is every shorter prefix of it.
    std::vector<std::byte> tampered = repaired;
    const std::size_t position = (static_cast<std::size_t>(selector) * 131 + frame.size()) % hy::kOrderEventFrameSize;
    tampered[position] ^= static_cast<std::byte>(1U << (selector & 7U));
    hy::DecodedOrderFrame ignored{};
    std::size_t ignored_size = 0;
    FUZZ_CHECK(decode(tampered, tampered.size(), ignored, ignored_size) != hy::FrameDecodeStatus::Ok);
    const std::size_t cut = (static_cast<std::size_t>(selector) * 7 + 1) % hy::kOrderEventFrameSize;
    FUZZ_CHECK(decode(repaired, cut, ignored, ignored_size) != hy::FrameDecodeStatus::Ok);
    return 0;
}
