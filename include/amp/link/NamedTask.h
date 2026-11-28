#pragma once

#include <functional>
#include <utility>

namespace pp::amp {

/**
 * A lane task with a name: the slow-turn report shows it (MeshRuntime::SlowTurn::slowest_what) rather than the
 * callable's type. It is a std::function<void()> like any task, so it passes through a host's posting ports unchanged:
 * `runtime.PostToIo(Named("warm peer link", [..] { .. }))`, or the same through a port that takes a std::function.
 */
struct NamedTask {
  /** A string literal (it must outlive the task). */
  const char* name = "";
  std::function<void()> fn;
  void operator()() const {
    if (fn) {
      fn();
    }
  }
};

inline NamedTask Named(const char* name, std::function<void()> fn) {
  return NamedTask{name, std::move(fn)};
}

/**
 * `task`'s name when it is a NamedTask, else null. A port that posts `task` inside a task of its own keeps the name
 * with `Named(TaskName(task), wrapper)` (a null name: the wrapper is posted as it is).
 */
inline const char* TaskName(const std::function<void()>& task) {
  const auto* named = task.target<NamedTask>();
  return named != nullptr ? named->name : nullptr;
}

/** `wrapper` named as `task` was, or `wrapper` itself when `task` had no name. */
inline std::function<void()> KeepTaskName(const std::function<void()>& task, std::function<void()> wrapper) {
  if (const char* name = TaskName(task)) {
    return Named(name, std::move(wrapper));
  }
  return wrapper;
}

} // namespace pp::amp
