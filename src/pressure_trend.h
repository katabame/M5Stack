// 気圧の上下（直近 3 時間の変化量）を求める。Arduino に依存しないので PC でもテストできる
#pragma once
#include <cstdint>

class PressureTrend {
 public:
  static constexpr int64_t SLOT_SEC = 600;        // 10 分ごとに平均して記録する
  static constexpr int SLOTS_PER_WINDOW = 18;     // 3 時間 = 18 区間
  static constexpr int MIN_SLOTS = 6;             // 1 時間分たまるまでは判定しない

  // 段階。しきい値は 3 時間あたりの変化量（hPa）。RISING / FALLING は Arduino のマクロと衝突するので使わない
  enum Level { DOWN_FAST = -2, DOWN = -1, STEADY = 0, UP = 1, UP_FAST = 2 };
  static constexpr float SLOW = 0.7f;  // これ未満は横ばい
  static constexpr float FAST = 2.0f;  // これ以上は急な変化

  // nowSec は起動からの秒数（巻き戻らない値）
  void add(float hpa, int64_t nowSec) {
    const int64_t slot = nowSec / SLOT_SEC;
    if (count_ > 0 && slot != currentSlot_) {
      push(currentSlot_, sum_ / count_);
      sum_ = 0;
      count_ = 0;
    }
    currentSlot_ = slot;
    sum_ += hpa;
    count_++;
  }

  // 3 時間あたりの変化量。履歴が 1〜3 時間のときは、その間の変化を 3 時間に換算する
  bool change3h(float& out) const {
    if (size_ == 0) return false;
    const Entry& latest = at(size_ - 1);
    for (int i = 0; i < size_; i++) {
      const Entry& e = at(i);
      const int64_t span = latest.slot - e.slot;
      if (span > SLOTS_PER_WINDOW) continue;  // 3 時間より古い
      if (span < MIN_SLOTS) return false;
      out = (latest.hpa - e.hpa) * SLOTS_PER_WINDOW / span;
      return true;
    }
    return false;
  }

  static Level level(float change) {
    if (change >= FAST) return UP_FAST;
    if (change >= SLOW) return UP;
    if (change <= -FAST) return DOWN_FAST;
    if (change <= -SLOW) return DOWN;
    return STEADY;
  }

 private:
  struct Entry {
    int64_t slot;
    float hpa;
  };
  static constexpr int CAPACITY = SLOTS_PER_WINDOW + 1;

  void push(int64_t slot, float hpa) {
    if (size_ == CAPACITY) {
      head_ = (head_ + 1) % CAPACITY;
      size_--;
    }
    buf_[(head_ + size_) % CAPACITY] = {slot, hpa};
    size_++;
  }
  const Entry& at(int i) const { return buf_[(head_ + i) % CAPACITY]; }

  Entry buf_[CAPACITY] = {};
  int head_ = 0, size_ = 0;
  int64_t currentSlot_ = 0;
  double sum_ = 0;
  int count_ = 0;
};
