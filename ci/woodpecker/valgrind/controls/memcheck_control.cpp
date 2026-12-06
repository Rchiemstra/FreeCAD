#include <cstdlib>

// Positive control: DEFECT unset. Allocates, initializes, frees.
// Negative control: DEFECT=1. Uninitialized read plus a definite leak.
int main()
{
    int* value = static_cast<int*>(std::malloc(sizeof(int)));
    if (std::getenv("DEFECT") != nullptr) {
        return *value;
    }
    *value = 1;
    const int result = *value;
    std::free(value);
    return result == 1 ? 0 : 1;
}
