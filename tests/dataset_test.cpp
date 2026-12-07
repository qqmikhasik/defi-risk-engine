/// @file
/// @brief FR-MODE-05, FR-DATA-06. Проверка опубликованного контрольного файла.
#include "sqlite_input.hpp"
#include "run_settings.hpp"
#include <gtest/gtest.h>

namespace defi_risk {
TEST(Dataset, ReadsPinnedVersionAndEveryBlock) {
    Dataset db(DRE_EXAMPLE_DIR "/control-v1.manifest");
    EXPECT_EQ(db.version,"control-v1");
    EXPECT_EQ(db.meta("provenance"),"synthetic");
    EXPECT_EQ(db.query("SELECT count(*) FROM delivery JOIN blocks USING(hash)").at(0).at(0),"10");
    EXPECT_TRUE(db.query("SELECT hash FROM blocks WHERE number=?", {"invalid' OR 1=1"}).empty());
}
TEST(Dataset, ReadsUnleveredCapitalInRawUnits) {
    auto s = read_settings(DRE_EXAMPLE_DIR "/control.conf");
    EXPECT_EQ(s.capital.str(),"1000000000");
    EXPECT_EQ(s.target,.8);
    EXPECT_EQ(s.epsilon,.0001);
    EXPECT_EQ(s.interval_minutes,10u);
}
}
