/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2026  nextpnr contributors
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#include <limits>
#include "gtest/gtest.h"
#include "router2.h"

USING_NEXTPNR_NAMESPACE

namespace {

bool box_contains(const BoundingBox &outer, const BoundingBox &inner)
{
    return inner.x0 >= outer.x0 && inner.x1 <= outer.x1 && inner.y0 >= outer.y0 && inner.y1 <= outer.y1;
}

bool boxes_overlap(const BoundingBox &a, const BoundingBox &b)
{
    if (a.x0 > a.x1 || a.y0 > a.y1 || b.x0 > b.x1 || b.y0 > b.y1)
        return false;
    return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1;
}

} // namespace

TEST(Router2PartitionTest, boundary_nets_stay_inside_assigned_thread_box)
{
    constexpr int mid_x = 10;
    constexpr int mid_y = 20;

    // Ending exactly on mid_x / mid_y belongs in the left / top closed interval.
    EXPECT_EQ(router2_partition_bin(BoundingBox(5, 10, mid_x, mid_y), mid_x, mid_y), 0);
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x, mid_y, mid_x, mid_y), mid_x, mid_y), 0);

    // Starting on mid_x / mid_y must NOT enter right / bottom bins (whose closed box starts at mid+1).
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x, 10, 15, 15), mid_x, mid_y), 4);
    EXPECT_EQ(router2_partition_bin(BoundingBox(12, mid_y, 15, 25), mid_x, mid_y), 7);
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x, mid_y, 15, 25), mid_x, mid_y), 8);

    // Starting at mid_x + 1 / mid_y + 1 enters the right / bottom closed interval.
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x + 1, 10, 15, mid_y), mid_x, mid_y), 1);
    EXPECT_EQ(router2_partition_bin(BoundingBox(5, mid_y + 1, mid_x, 25), mid_x, mid_y), 2);
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x + 1, mid_y + 1, 15, 25), mid_x, mid_y), 3);

    // Straddling only one axis lands in vertical (4,5) or horizontal (6,7) half bins.
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x, 0, mid_x + 2, mid_y), mid_x, mid_y), 4);
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x, mid_y + 1, mid_x + 2, 30), mid_x, mid_y), 5);
    EXPECT_EQ(router2_partition_bin(BoundingBox(0, mid_y, mid_x, mid_y + 2), mid_x, mid_y), 6);
    EXPECT_EQ(router2_partition_bin(BoundingBox(mid_x + 1, mid_y, 20, mid_y + 2), mid_x, mid_y), 7);
}

TEST(Router2PartitionTest, thread_boxes_are_pairwise_disjoint_per_phase)
{
    for (int mid_x : {0, 1, 10, std::numeric_limits<int>::max()}) {
        for (int mid_y : {0, 1, 20, std::numeric_limits<int>::max()}) {
            for (int i = 0; i < 4; i++) {
                for (int j = i + 1; j < 4; j++)
                    EXPECT_FALSE(boxes_overlap(router2_thread_bb(i, mid_x, mid_y),
                                               router2_thread_bb(j, mid_x, mid_y)));
            }
            EXPECT_FALSE(boxes_overlap(router2_thread_bb(4, mid_x, mid_y), router2_thread_bb(5, mid_x, mid_y)));
            EXPECT_FALSE(boxes_overlap(router2_thread_bb(6, mid_x, mid_y), router2_thread_bb(7, mid_x, mid_y)));
        }
    }
}

TEST(Router2PartitionTest, exhaustive_containment_around_split_lines)
{
    constexpr int mid_x = 10;
    constexpr int mid_y = 20;
    for (int x0 = 8; x0 <= 12; x0++) {
        for (int x1 = x0; x1 <= 12; x1++) {
            for (int y0 = 18; y0 <= 22; y0++) {
                for (int y1 = y0; y1 <= 22; y1++) {
                    BoundingBox bb(x0, y0, x1, y1);
                    int bin = router2_partition_bin(bb, mid_x, mid_y);
                    EXPECT_GE(bin, 0);
                    EXPECT_LE(bin, 8);
                    EXPECT_TRUE(box_contains(router2_thread_bb(bin, mid_x, mid_y), bb))
                            << "bb=(" << x0 << "," << y0 << "," << x1 << "," << y1 << ") bin=" << bin;
                }
            }
        }
    }
}

TEST(Router2PartitionTest, negative_or_empty_boxes_fall_back_to_single_thread)
{
    EXPECT_EQ(router2_partition_bin(BoundingBox(-1, 0, 5, 5), 10, 20), 8);
    EXPECT_EQ(router2_partition_bin(BoundingBox(0, -1, 5, 5), 10, 20), 8);
    EXPECT_EQ(router2_partition_bin(BoundingBox(6, 0, 5, 5), 10, 20), 8);
    EXPECT_EQ(router2_partition_bin(BoundingBox(0, 6, 5, 5), 10, 20), 8);
    EXPECT_EQ(router2_partition_bin(BoundingBox(10, 10, 12, 12), std::numeric_limits<int>::max(),
                                    std::numeric_limits<int>::max()),
              0);
}
