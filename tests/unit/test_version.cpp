#include "core/build_info.hpp"
#include "core/version.hpp"

#include <gtest/gtest.h>

TEST(Version, DescriptionNamesProductAndVersion) {
    const std::string d = packer::build_description();
    EXPECT_NE(d.find(packer::build_info::product_name), std::string::npos);
    EXPECT_NE(d.find(packer::build_info::version), std::string::npos);
}
