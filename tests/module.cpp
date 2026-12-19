#include "translate.hpp"
#include <iostream>
#include <iterator>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    bool fragment = std::string_view(argv[1]) == "fragment";
    std::string text{std::istreambuf_iterator<char>(std::cin), {}};
    auto words = gxpu::glsl_module(text, fragment);
    std::cerr << gxpu::extended_module_source(words, fragment);
    for (auto word : words) std::cout << word << ' ';
}
