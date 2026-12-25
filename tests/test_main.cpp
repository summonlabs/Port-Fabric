#include "pf_test.hpp"

int main(int argc, char** argv) { return pf_test::run_all(argc > 1 ? argv[1] : nullptr); }
