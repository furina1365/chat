#include "allocation_fault.hpp"

#include <cstdlib>
#include <new>

// Test executable replacement, so allocations inside libstdc++ also see the fault.
void *operator new(std::size_t size)
{
  if (chat::test::AllocationFault::Consume(size))
    throw std::bad_alloc();
  while (true)
  {
    if (void *memory = std::malloc(size ? size : 1))
      return memory;
    if (const auto handler = std::get_new_handler())
      handler();
    else
      throw std::bad_alloc();
  }
}

void operator delete(void *memory) noexcept { std::free(memory); }
void operator delete(void *memory, std::size_t) noexcept { std::free(memory); }
