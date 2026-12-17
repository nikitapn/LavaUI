#include "headless_gpu.hpp"
#include <gtest/gtest.h>
#include <gmock/gmock.h>

// Main test runner
int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    ::testing::InitGoogleMock(&argc, argv);
    
    std::cout << "Running Voxel System Unit Tests...\n";
    std::cout << "=================================\n";
    
    const int result = RUN_ALL_TESTS();
    cms::test::releaseHeadless();
    return result;
}