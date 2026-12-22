#include "abatement_status.h"

#include <gtest/gtest.h>
#include <vector>

using namespace coupler::abatement;
using namespace coupler::modbus;

namespace {
std::vector<std::uint16_t>
fullBlock()
{
    std::vector<std::uint16_t> registers(28, 0);
    registers[0] = 0;                              // FULL
    registers[1] = 0b0010101;                      // ready, remote_enabled, control_held
    registers[2] = 0;                              // target FULL
    registers[3] = 25;                             // 2.5 s left
    registers[5] = 7;                              // owner
    registers[7] = 1234;                           // scan counter
    registers[8] = 0x0000, registers[9] = 0x4190;  // fuel 18.0f
    registers[18] = 100;                           // fuel total
    registers[26] = 3600;                          // uptime
    return registers;
}
}  // namespace

TEST(AbatementStatus, DecodesTheBlock)
{
    auto status = coupler::abatement::decodeStatus(fullBlock());
    ASSERT_TRUE(status.ok());
    EXPECT_EQ(status.value().state, coupler::abatement::State::Full);
    EXPECT_TRUE(status.value().ready);
    EXPECT_TRUE(status.value().remoteEnabled);
    EXPECT_TRUE(status.value().controlHeld);
    EXPECT_FALSE(status.value().watchdogTripped);
    EXPECT_DOUBLE_EQ(status.value().transitionRemainingS, 2.5);
    EXPECT_EQ(status.value().controlOwner, 7);
    EXPECT_EQ(status.value().scanCounter, 1234);
    EXPECT_FLOAT_EQ(status.value().fuelSlm, 18.0f);
    EXPECT_EQ(status.value().fuelTotalSl, 100u);
    EXPECT_EQ(status.value().uptimeS, 3600u);
}

TEST(AbatementStatus, UnknownStateCodeIsSemantic)
{
    auto registers = fullBlock();
    registers[0] = 8;
    auto status = coupler::abatement::decodeStatus(registers);
    ASSERT_FALSE(status.ok());
    EXPECT_EQ(status.error().kind, ErrorClass::Semantic);
}

TEST(AbatementStatus, WrongSizeIsSemantic)
{
    std::vector<std::uint16_t> registers(27, 0);
    auto status = coupler::abatement::decodeStatus(registers);
    ASSERT_FALSE(status.ok());
    EXPECT_EQ(status.error().kind, ErrorClass::Semantic);
}
