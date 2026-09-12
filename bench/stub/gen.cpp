#include <iostream>
#include <random>
int main() {
    unsigned long long s;
    if (!(std::cin >> s)) s = std::random_device{}();
    std::mt19937_64 g(s);
    std::uniform_int_distribution<long long> d(1, 1000000);
    long long a = d(g), b = d(g);
    std::cout << a << " " << b << "\n";
}
