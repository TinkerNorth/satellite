// SPDX-License-Identifier: LGPL-3.0-or-later

// Pure, fuzz-safe, read-only LiteDB v5 page + BSON document reader.
#pragma once

#include "core/byte_order.h"
#include "core/hex.h"
#include "core/screen/parsers/parser_common.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace satellite::screen::parsers {

inline constexpr size_t LITEDB_V5_PAGE_SIZE = 8192U;
inline constexpr size_t LITEDB_PAGE_HEADER_SIZE = 32U;
inline constexpr size_t LITEDB_DATA_BLOCK_HEADER = 6U;
inline constexpr uint8_t LITEDB_PAGE_TYPE_DATA = 4U;
inline constexpr uint32_t LITEDB_EMPTY_PAGE_ID = 0xFFFFFFFFU;
inline constexpr std::string_view LITEDB_HEADER_MAGIC = "** This is a LiteDB file **";
inline constexpr size_t LITEDB_MAX_CHAIN_HOPS = 64U;
inline constexpr size_t LITEDB_MAX_DOC_BYTES = size_t{2} * 1024U * 1024U;
inline constexpr size_t LITEDB_MAX_TOTAL_DOCS = 32768U;
inline constexpr size_t LITEDB_MAX_TOTAL_ASSEMBLED_BYTES = size_t{64} * 1024U * 1024U;
inline constexpr int MAX_BSON_DEPTH = 12;

struct BsonField {
    uint8_t type = 0;
    std::string_view key;
    std::span<const uint8_t> raw;
    uint8_t binarySubtype = 0;
    std::string_view strVal;
    int64_t intVal = 0;
    double doubleVal = 0.0;
    bool boolVal = false;
};

inline int64_t readLE64s(const uint8_t* p) noexcept {
    const uint64_t lo = readLE32(p);
    const uint64_t hi = readLE32(p + 4U);
    return static_cast<int64_t>((hi << 32U) | lo);
}

inline std::string formatGuidUuid(const uint8_t bytes[16], uint8_t subtype) {
    std::array<uint8_t, 16> ordered{};
    if (subtype == 0x03U) {
        ordered[0] = bytes[3];
        ordered[1] = bytes[2];
        ordered[2] = bytes[1];
        ordered[3] = bytes[0];
        ordered[4] = bytes[5];
        ordered[5] = bytes[4];
        ordered[6] = bytes[7];
        ordered[7] = bytes[6];
        for (size_t i = 8U; i < 16U; ++i) ordered[i] = bytes[i];
    } else {
        std::memcpy(ordered.data(), bytes, 16U);
    }
    std::string out;
    out.reserve(36U);
    for (size_t i = 0; i < 16U; ++i) {
        if (i == 4U || i == 6U || i == 8U || i == 10U) out.push_back('-');
        appendHexByte(out, ordered[i]);
    }
    return out;
}

inline bool isValidLiteDbV5Header(std::span<const uint8_t> dbBytes) noexcept {
    if (dbBytes.size() < LITEDB_V5_PAGE_SIZE) return false;
    const std::string_view magic(reinterpret_cast<const char*>(dbBytes.data() + 32U),
                                 LITEDB_HEADER_MAGIC.size());
    return magic == LITEDB_HEADER_MAGIC && dbBytes[59U] == 8U;
}

inline bool readLiteDbSlot(std::span<const uint8_t> dbBytes, uint32_t pageId, uint8_t slotIdx,
                           std::span<const uint8_t>& outBlock, uint16_t& outSlotPos) noexcept {
    const size_t pageCount = dbBytes.size() / LITEDB_V5_PAGE_SIZE;
    if (pageId >= pageCount) return false;
    const size_t pageStart = static_cast<size_t>(pageId) * LITEDB_V5_PAGE_SIZE;
    const uint8_t* const page = dbBytes.data() + pageStart;
    if (page[4U] != LITEDB_PAGE_TYPE_DATA) return false;
    const size_t footerRel = LITEDB_V5_PAGE_SIZE - (static_cast<size_t>(slotIdx) + 1U) * 4U;
    static_assert(LITEDB_V5_PAGE_SIZE - (size_t{256U} * 4U) >= LITEDB_PAGE_HEADER_SIZE);
    const uint16_t slotLen = readLE16(page + footerRel);
    const uint16_t slotPos = readLE16(page + footerRel + 2U);
    if (slotLen < LITEDB_DATA_BLOCK_HEADER || slotPos < LITEDB_PAGE_HEADER_SIZE) return false;
    if (static_cast<size_t>(slotPos) + static_cast<size_t>(slotLen) > footerRel) return false;
    outBlock = std::span<const uint8_t>(page + slotPos, slotLen);
    outSlotPos = slotPos;
    return true;
}

template <typename Callback>
void forEachLiteDbBsonDocument(std::span<const uint8_t> dbBytes, Callback&& onDoc) {
    if (!isValidLiteDbV5Header(dbBytes)) return;
    const size_t pageCount = dbBytes.size() / LITEDB_V5_PAGE_SIZE;
    std::vector<uint8_t> assembled;
    std::set<std::pair<uint32_t, uint16_t>> seenHeads;
    size_t totalDocs = 0U;
    size_t totalAssembledBytes = 0U;

    for (size_t pageId = 1U; pageId < pageCount; ++pageId) {
        const size_t pageStart = pageId * LITEDB_V5_PAGE_SIZE;
        const uint8_t* const page = dbBytes.data() + pageStart;
        if (page[4U] != LITEDB_PAGE_TYPE_DATA) continue;
        const uint8_t highestIndex = page[30U];
        if (highestIndex == 0xFFU) continue;

        for (unsigned slot = 0U; slot <= static_cast<unsigned>(highestIndex); ++slot) {
            if (totalDocs >= LITEDB_MAX_TOTAL_DOCS ||
                totalAssembledBytes >= LITEDB_MAX_TOTAL_ASSEMBLED_BYTES) {
                return;
            }
            std::span<const uint8_t> head;
            uint16_t headPos = 0U;
            if (!readLiteDbSlot(dbBytes, static_cast<uint32_t>(pageId), static_cast<uint8_t>(slot),
                                head, headPos)) {
                continue;
            }
            if (head[0] != 0U) continue;
            if (!seenHeads.insert({static_cast<uint32_t>(pageId), headPos}).second) continue;

            uint32_t nextPage = readLE32(head.data() + 1U);
            uint8_t nextSlot = head[5U];

            if (nextPage == LITEDB_EMPTY_PAGE_ID) {
                const auto payload = head.subspan(LITEDB_DATA_BLOCK_HEADER);
                if (payload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                    return;
                }
                totalAssembledBytes += payload.size();
                ++totalDocs;
                onDoc(payload);
                continue;
            }

            assembled.clear();
            const auto firstPayload = head.subspan(LITEDB_DATA_BLOCK_HEADER);
            if (firstPayload.size() > LITEDB_MAX_DOC_BYTES ||
                firstPayload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                return;
            }
            assembled.insert(assembled.end(), firstPayload.begin(), firstPayload.end());
            totalAssembledBytes += firstPayload.size();

            std::set<std::pair<uint32_t, uint16_t>> visited;
            visited.insert({static_cast<uint32_t>(pageId), headPos});
            bool chainOk = true;
            for (size_t hop = 0; hop < LITEDB_MAX_CHAIN_HOPS && nextPage != LITEDB_EMPTY_PAGE_ID;
                 ++hop) {
                std::span<const uint8_t> seg;
                uint16_t segPos = 0U;
                if (!readLiteDbSlot(dbBytes, nextPage, nextSlot, seg, segPos)) {
                    chainOk = false;
                    break;
                }
                if (seg[0] != 1U || !visited.insert({nextPage, segPos}).second) {
                    chainOk = false;
                    break;
                }
                const auto segPayload = seg.subspan(LITEDB_DATA_BLOCK_HEADER);
                if (assembled.size() + segPayload.size() > LITEDB_MAX_DOC_BYTES) {
                    chainOk = false;
                    break;
                }
                if (segPayload.size() > LITEDB_MAX_TOTAL_ASSEMBLED_BYTES - totalAssembledBytes) {
                    return;
                }
                assembled.insert(assembled.end(), segPayload.begin(), segPayload.end());
                totalAssembledBytes += segPayload.size();
                nextPage = readLE32(seg.data() + 1U);
                nextSlot = seg[5U];
            }
            if (chainOk && nextPage == LITEDB_EMPTY_PAGE_ID) {
                ++totalDocs;
                onDoc(std::span<const uint8_t>(assembled.data(), assembled.size()));
            }
        }
    }
}

template <typename OnField>
bool walkBsonDocument(std::span<const uint8_t> doc, int depth, OnField&& onField) {
    if (depth > MAX_BSON_DEPTH || doc.size() < 5U) return false;
    const auto declaredLen = static_cast<int32_t>(readLE32(doc.data()));
    if (declaredLen < 5 || static_cast<size_t>(declaredLen) > doc.size()) return false;
    const auto end = static_cast<size_t>(declaredLen);
    if (doc[end - 1U] != 0U) return false;

    size_t pos = 4U;
    while (pos < end - 1U) {
        const uint8_t type = doc[pos++];
        if (type == 0U) break;
        const size_t keyStart = pos;
        while (pos < end - 1U && doc[pos] != 0U) ++pos;
        if (pos >= end - 1U) return false;
        const std::string_view key(reinterpret_cast<const char*>(doc.data() + keyStart),
                                   pos - keyStart);
        ++pos;

        BsonField field;
        field.type = type;
        field.key = key;

        switch (type) {
        case 0x01U: {
            if (pos + 8U > end) return false;
            double v = 0.0;
            std::memcpy(&v, doc.data() + pos, 8U);
            field.doubleVal = v;
            pos += 8U;
            break;
        }
        case 0x02U:
        case 0x0DU: {
            if (pos + 4U > end) return false;
            const auto slen = static_cast<int32_t>(readLE32(doc.data() + pos));
            pos += 4U;
            if (slen < 1 || pos + static_cast<size_t>(slen) > end) return false;
            field.strVal = std::string_view(reinterpret_cast<const char*>(doc.data() + pos),
                                            static_cast<size_t>(slen - 1));
            pos += static_cast<size_t>(slen);
            break;
        }
        case 0x03U:
        case 0x04U: {
            if (pos + 4U > end) return false;
            const auto subLen = static_cast<int32_t>(readLE32(doc.data() + pos));
            if (subLen < 5 || pos + static_cast<size_t>(subLen) > end) return false;
            field.raw = doc.subspan(pos, static_cast<size_t>(subLen));
            pos += static_cast<size_t>(subLen);
            break;
        }
        case 0x05U: {
            if (pos + 5U > end) return false;
            const auto blen = static_cast<int32_t>(readLE32(doc.data() + pos));
            const uint8_t subtype = doc[pos + 4U];
            pos += 5U;
            if (blen < 0 || pos + static_cast<size_t>(blen) > end) return false;
            field.binarySubtype = subtype;
            field.raw = doc.subspan(pos, static_cast<size_t>(blen));
            pos += static_cast<size_t>(blen);
            break;
        }
        case 0x07U:
            if (pos + 12U > end) return false;
            field.raw = doc.subspan(pos, 12U);
            pos += 12U;
            break;
        case 0x08U:
            if (pos + 1U > end) return false;
            field.boolVal = doc[pos++] != 0U;
            break;
        case 0x09U:
        case 0x11U:
        case 0x12U:
            if (pos + 8U > end) return false;
            field.intVal = readLE64s(doc.data() + pos);
            pos += 8U;
            break;
        case 0x0AU:
        case 0xFFU:
        case 0x7FU:
            break;
        case 0x0BU:
            for (int part = 0; part < 2; ++part) {
                while (pos < end - 1U && doc[pos] != 0U) ++pos;
                if (pos >= end - 1U) return false;
                ++pos;
            }
            break;
        case 0x10U:
            if (pos + 4U > end) return false;
            field.intVal = static_cast<int32_t>(readLE32(doc.data() + pos));
            pos += 4U;
            break;
        case 0x13U:
            if (pos + 16U > end) return false;
            pos += 16U;
            break;
        default:
            return false;
        }
        onField(field);
    }
    return true;
}

inline std::string bsonFieldToGuid(const BsonField& f) {
    if (f.type == 0x05U && f.raw.size() == 16U &&
        (f.binarySubtype == 0x03U || f.binarySubtype == 0x04U)) {
        return formatGuidUuid(f.raw.data(), f.binarySubtype);
    }
    if (f.type == 0x02U && f.strVal.size() == 36U && f.strVal[8] == '-' && f.strVal[13] == '-' &&
        f.strVal[18] == '-' && f.strVal[23] == '-') {
        std::string out(f.strVal);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return asciiLower(static_cast<char>(c)); });
        return out;
    }
    return {};
}

} // namespace satellite::screen::parsers
