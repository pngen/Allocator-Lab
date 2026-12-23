// Allocator Lab 1.0.0 test driver.
#include "tests/test_framework.hpp"
int main(int argc, char** argv) { return ::al_test::run_all(argc > 1 ? argv[1] : ""); }
