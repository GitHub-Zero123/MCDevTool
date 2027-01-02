#pragma once

// Stands in for PPQSort, the parallel sort newer Tracy versions depend on. The captures here are small, one thread sorts
// them as before.
#include "tracy_pdqsort.h"

namespace ppqsort {
namespace execution { inline constexpr struct Parallel {} par; } // namespace execution

template <class Iterator, class... Compare>
void sort(execution::Parallel, Iterator begin, Iterator end, Compare... compare) {
    tracy::pdqsort_branchless(begin, end, compare...);
}
} // namespace ppqsort
