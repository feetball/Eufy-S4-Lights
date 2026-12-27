// Host build stand-in for the bits of FreeRTOS server.cpp uses: a queue of
// fixed-size items and tasks, on std::thread.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)

struct FakeQueue {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<std::vector<uint8_t>> items;
  size_t itemSize, capacity;
};
typedef FakeQueue* QueueHandle_t;

inline QueueHandle_t xQueueCreate(size_t capacity, size_t itemSize) {
  FakeQueue* q = new FakeQueue;
  q->capacity = capacity;
  q->itemSize = itemSize;
  return q;
}

inline BaseType_t xQueueSend(QueueHandle_t q, const void* item, TickType_t) {
  std::lock_guard<std::mutex> lock(q->mutex);
  if (q->items.size() >= q->capacity) return pdFALSE;
  const uint8_t* bytes = static_cast<const uint8_t*>(item);
  q->items.emplace_back(bytes, bytes + q->itemSize);
  q->ready.notify_one();
  return pdTRUE;
}

inline BaseType_t xQueueReceive(QueueHandle_t q, void* item, TickType_t) {
  std::unique_lock<std::mutex> lock(q->mutex);
  q->ready.wait(lock, [q] { return !q->items.empty(); });
  memcpy(item, q->items.front().data(), q->itemSize);
  q->items.pop_front();
  return pdTRUE;
}

typedef void (*TaskFunction_t)(void*);
inline BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char*, uint32_t, void* arg, int, void*, int) {
  std::thread(fn, arg).detach();
  return pdTRUE;
}
