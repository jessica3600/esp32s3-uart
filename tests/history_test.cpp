#include "../ESP32UARTBridge/ByteHistory.h"
#include <cassert>
#include <iostream>
#include <vector>

int main() {
  size_t checked = 0;
  uint32_t random = 0x138be42;
  auto next = [&] { random ^= random << 13; random ^= random >> 17; random ^= random << 5; return random; };
  for (size_t capacity : {size_t(1), size_t(2), size_t(17), size_t(4096)}) {
    std::vector<uint8_t> storage(capacity + 2, 0xa5), oracle;
    ByteHistory history; history.begin(storage.data() + 1, capacity);
    uint64_t fastCursor = 0, slowCursor = 0;
    for (unsigned round = 0; round < 2000; ++round) {
      const size_t count = next() % (2 * capacity + 1);
      std::vector<uint8_t> block(count);
      for (auto &b : block) b = static_cast<uint8_t>(next());
      history.append(block.data(), count); oracle.insert(oracle.end(), block.begin(), block.end());
      assert(history.head() == oracle.size());
      const uint64_t floor = oracle.size() > capacity ? oracle.size() - capacity : 0;
      assert(history.oldest() == floor);
      for (uint64_t cursor : {uint64_t(0), fastCursor, slowCursor, history.head(), history.head() + 99}) {
        const size_t maximum = next() % (capacity + 1);
        std::vector<uint8_t> out(maximum + 2, 0x5a);
        const auto result = history.copy(cursor, out.data() + 1, maximum);
        const uint64_t start = std::min<uint64_t>(oracle.size(), std::max(cursor, floor));
        assert(result.start == start);
        assert(result.lost == (cursor < floor ? floor - cursor : 0));
        assert(result.size == std::min<uint64_t>(maximum, oracle.size() - start));
        assert(result.next == start + result.size);
        for (size_t i = 0; i < result.size; ++i) assert(out[i + 1] == oracle[start + i]);
        assert(out.front() == 0x5a && out.back() == 0x5a);
        ++checked;
      }
      uint8_t out[64]; fastCursor = history.copy(fastCursor, out, sizeof(out)).next;
      if (round % 13 == 0) slowCursor = history.copy(slowCursor, out, sizeof(out)).next;
      assert(storage.front() == 0xa5 && storage.back() == 0xa5);
    }
  }
  std::cout << checked << " history reads matched the independent byte-stream oracle\n";
}
