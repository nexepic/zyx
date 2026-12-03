#include <gtest/gtest.h>
#include "graph/storage/relocatable/allocation/SlottedPage.hpp"
#include "graph/utils/ChecksumUtils.hpp"
#include <array>
#include <algorithm>
#include <numeric>

namespace {
using namespace graph::storage;
TEST(SlottedReadViewIntervals, SlotOrderHolesAndZeroLengthDoNotChangeOverlapChecks) {
    PageOwnerHeader owner;
    owner.page_id=PageId(17); owner.owner_id=3; owner.kind=PageOwnerKind::POK_PROPERTY;
    owner.payload_bytes=RSS_PAGE_OWNER_MAX_PAYLOAD_BYTES;
    owner.generation=Generation(1); owner.committed_lsn=LogSequenceNumber(1);
    auto page=SlottedPage::create(owner);
    for (uint8_t value=1;value<=6;++value) {
        std::array<std::byte,8> data; data.fill(std::byte{value});
        const auto ref=page.insert(data);
        if (value==6) page.erase(ref);
    }
    const auto empty=page.insert({});
    ASSERT_EQ(page.read(empty).size(),0U);
    std::array<std::byte,3> temp{};
    page.erase(page.insert(temp));
    const auto bytes=page.serialize();
    constexpr size_t crcOffset=52;
    auto seal=[](auto& image) {
        LittleEndianCodec::writeU32(image,crcOffset,0U);
        LittleEndianCodec::writeU32(image,crcOffset,graph::utils::calculateCrc(image.data(),image.size()));
    };
    std::array<size_t,5> order{0,1,2,3,4};
    do {
        auto candidate=bytes;
        for(size_t i=0;i<order.size();++i)
            std::copy_n(bytes.begin()+RSS_SLOTTED_PAGE_HEADER_BYTES+order[i]*RSS_SLOTTED_PAGE_SLOT_BYTES,
                RSS_SLOTTED_PAGE_SLOT_BYTES,candidate.begin()+RSS_SLOTTED_PAGE_HEADER_BYTES+i*RSS_SLOTTED_PAGE_SLOT_BYTES);
        seal(candidate);
        auto view=SlottedPageReadView::open(owner,candidate);
        for(uint16_t i=0;i<order.size();++i){
            auto record=view.read({owner.page_id,i,1U});
            ASSERT_EQ(record.size(),8U);
            EXPECT_TRUE(std::ranges::all_of(record,[&](std::byte b){return b==std::byte(order[i]+1);}));
        }
        for (uint16_t bad=1;bad<order.size();++bad) for (int shift : {0,1}) {
            auto broken=candidate;
            auto start=LittleEndianCodec::readU16(broken,RSS_SLOTTED_PAGE_HEADER_BYTES);
            LittleEndianCodec::writeU16(broken,RSS_SLOTTED_PAGE_HEADER_BYTES+bad*RSS_SLOTTED_PAGE_SLOT_BYTES,start+(start+8==bytes.size()?-shift:shift));
            seal(broken);
            try{(void)SlottedPageReadView::open(owner,broken);FAIL()<<"duplicate payload range";}
            catch(const FormatException&e){EXPECT_NE(std::string(e.what()).find("overlap"),std::string::npos);}
        }
    } while(std::next_permutation(order.begin(),order.end()));
}
}
