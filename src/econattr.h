#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

// CEconItemAttribute, layout read off client.dll CAttributeList::SetRuntimeAttributeValue
// (rva 0x3A7C60, 2026-12): `cmp word [rdx+rcx*8+8], r10w` = index is uint16 at +8, value at
// +0xC, stride 24. The old struct had the value at +0x10 = m_nRefundableCurrency.
struct CEconItemAttribute
{
    void*    pad = nullptr;                      // vtable
    uint16_t m_iAttributeDefinitionIndex = 0;
    uint16_t pad16 = 0;                          // engine leaves garbage here
    float    m_flValue = 0.f;
    int      m_nRefundableCurrency = 0;
    int      pad32 = 0;

    CEconItemAttribute() = default;
    CEconItemAttribute(uint16_t idx, float val) : m_iAttributeDefinitionIndex(idx), m_flValue(val) {}
};
static_assert(sizeof(CEconItemAttribute) == 24, "CEconItemAttribute stride");
static_assert(offsetof(CEconItemAttribute, m_flValue) == 0xC, "CEconItemAttribute value");

// True when the list already holds exactly this value. Raw bits, not ==: paint kit ids are ints
// stored as float bits and can be NaN.
inline bool EconAttr_Has(const CEconItemAttribute* a, int n, uint32_t index, float value)
{
    if (reinterpret_cast<uintptr_t>(a) < 0x10000 || n <= 0 || n > 64) return false;
    for (int i = 0; i < n; ++i)
        if (a[i].m_iAttributeDefinitionIndex == index)
            return std::memcmp(&a[i].m_flValue, &value, sizeof(value)) == 0;
    return false;
}
