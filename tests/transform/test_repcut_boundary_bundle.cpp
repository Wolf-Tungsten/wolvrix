#include "transform/repcut_boundary_bundle.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[repcut-boundary-bundle-tests] " << message << '\n';
        return 1;
    }

} // namespace

int main()
{
    using wolvrix::lib::transform::detail::RepcutBoundaryBundleResult;
    using wolvrix::lib::transform::detail::RepcutBoundaryValueDesc;
    using wolvrix::lib::transform::detail::buildRepcutBoundaryBundles;

    const std::vector<RepcutBoundaryValueDesc> values = {
        {.valueKey = 1, .ownerPart = 1, .width = 8, .dstParts = {2}},
        {.valueKey = 2, .ownerPart = 1, .width = 4, .dstParts = {2}},
        {.valueKey = 3, .ownerPart = 1, .width = 1, .dstParts = {2, 3}},
        {.valueKey = 4, .ownerPart = 1, .width = 2, .dstParts = {3, 2, 3}},
        {.valueKey = 5, .ownerPart = 1, .width = 7, .dstParts = {3}},
        {.valueKey = 6, .ownerPart = 2, .width = 4, .dstParts = {3}},
        {.valueKey = 7, .ownerPart = 2, .width = 5, .dstParts = {3}},
    };

    const RepcutBoundaryBundleResult result = buildRepcutBoundaryBundles(values);
    if (result.groups.size() != 3)
    {
        return fail("expected 3 grouped bundles");
    }

    if (result.groups[0].ownerPart != 1 || result.groups[0].dstSignature != "p2" ||
        result.groups[0].members != std::vector<uint64_t>({1, 2}) || result.groups[0].totalWidth != 12)
    {
        return fail("unexpected bundle layout for owner=1,dst=p2");
    }
    if (result.groups[1].ownerPart != 1 || result.groups[1].dstSignature != "p2_p3" ||
        result.groups[1].members != std::vector<uint64_t>({3, 4}) || result.groups[1].totalWidth != 3)
    {
        return fail("unexpected bundle layout for owner=1,dst=p2_p3");
    }
    if (result.groups[2].ownerPart != 2 || result.groups[2].dstSignature != "p3" ||
        result.groups[2].members != std::vector<uint64_t>({6, 7}) || result.groups[2].totalWidth != 9)
    {
        return fail("unexpected bundle layout for owner=2,dst=p3");
    }

    const auto member1 = result.members.find(1);
    const auto member2 = result.members.find(2);
    const auto member3 = result.members.find(3);
    const auto member4 = result.members.find(4);
    const auto member6 = result.members.find(6);
    const auto member7 = result.members.find(7);
    if (member1 == result.members.end() || member2 == result.members.end() ||
        member3 == result.members.end() || member4 == result.members.end() ||
        member6 == result.members.end() || member7 == result.members.end())
    {
        return fail("expected grouped members to have slice layouts");
    }
    if (member1->second.groupIndex != 0 || member1->second.sliceStart != 4 || member1->second.sliceEnd != 11)
    {
        return fail("unexpected slice layout for value 1");
    }
    if (member2->second.groupIndex != 0 || member2->second.sliceStart != 0 || member2->second.sliceEnd != 3)
    {
        return fail("unexpected slice layout for value 2");
    }
    if (member3->second.groupIndex != 1 || member3->second.sliceStart != 2 || member3->second.sliceEnd != 2)
    {
        return fail("unexpected slice layout for value 3");
    }
    if (member4->second.groupIndex != 1 || member4->second.sliceStart != 0 || member4->second.sliceEnd != 1)
    {
        return fail("unexpected slice layout for value 4");
    }
    if (member6->second.groupIndex != 2 || member6->second.sliceStart != 5 || member6->second.sliceEnd != 8)
    {
        return fail("unexpected slice layout for value 6");
    }
    if (member7->second.groupIndex != 2 || member7->second.sliceStart != 0 || member7->second.sliceEnd != 4)
    {
        return fail("unexpected slice layout for value 7");
    }
    if (result.members.find(5) != result.members.end())
    {
        return fail("single connectivity value should not be bundled");
    }

    const std::vector<RepcutBoundaryValueDesc> chunks = {
        {4, 0, 17, {1, 2}}, {1, 0, 3, {2, 1}}, {2, 0, 5, {1, 2}},
        {3, 0, 2, {1, 2}}, {5, 1, 9, {0}},
    };
    const auto capped = buildRepcutBoundaryBundles(chunks, 8);
    if (capped.groups.size() != 7 || capped.groups[0].members != std::vector<uint64_t>{1, 2} ||
        capped.members.at(1).sliceStart != 5 || capped.members.at(2).sliceStart != 0 ||
        capped.groups[1].members != std::vector<uint64_t>{3})
        return fail("whole values including an exact fill must retain their bit order");
    for (const auto &group : capped.groups)
        if (group.totalWidth < 1 || group.totalWidth > 8) return fail("oversized physical port");
    if (capped.groups[2].sourceLowBit != 0 || capped.groups[3].sourceLowBit != 8 ||
        capped.groups[4].sourceLowBit != 16 || capped.groups[4].totalWidth != 1 ||
        capped.groups[6].sourceLowBit != 8 || capped.groups[6].totalWidth != 1)
        return fail("oversized single values must be split at exact bit offsets");

    const std::vector<RepcutBoundaryValueDesc> negIsolated = {
        {.valueKey = 10, .ownerPart = 0, .width = 64, .dstParts = {1}, .negedgeMutable = false},
        {.valueKey = 11, .ownerPart = 0, .width = 64, .dstParts = {1}, .negedgeMutable = false},
        {.valueKey = 12, .ownerPart = 0, .width = 1, .dstParts = {1}, .negedgeMutable = true},
        {.valueKey = 13, .ownerPart = 0, .width = 1, .dstParts = {1}, .negedgeMutable = true},
    };
    const auto negRes = buildRepcutBoundaryBundles(negIsolated, 2048);
    if (negRes.groups.size() != 2)
    {
        return fail("negedgeMutable boundary values must never be bundled with posedge values");
    }
    bool sawPosGroup = false;
    bool sawNegGroup = false;
    for (const auto &grp : negRes.groups)
    {
        if (grp.dstSignature == "p1" && grp.members == std::vector<uint64_t>({10, 11}) && grp.totalWidth == 128)
            sawPosGroup = true;
        if (grp.dstSignature == "neg_p1" && grp.members == std::vector<uint64_t>({12, 13}) && grp.totalWidth == 2)
            sawNegGroup = true;
    }
    if (!sawPosGroup || !sawNegGroup)
    {
        return fail("unexpected group signatures/members for negedge-isolated boundary bundles");
    }
    return 0;
}
