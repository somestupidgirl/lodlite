#pragma once
// The main thread's frame: work that changes the scene graph runs here, after the frame's
// rendering (the call at Main::Update, ID 36564+0xC26; 1.7.104: +0xC38). SKSE's AddTask is not this: its tasks
// run on the job threads (seen in game: six threads), concurrently with the renderer.

#include <functional>

namespace lodlite::engine {

bool InstallFrameHook();

// Runs at every frame point from now on (main thread).
void AddFrameCallback(std::function<void()> a_callback);

// Runs once at the next frame point (main thread). Any thread may queue.
void QueueMainThreadTask(std::function<void()> a_task);

}
