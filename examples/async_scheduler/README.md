# Async Request Scheduler Example

Demonstrates Atlas's optional bounded `atlas::scheduler::request_scheduler` paired with the Linux/POSIX `atlas::adapters::posix_scheduler_worker` background thread.

## What It Shows

- Submitting prioritized asynchronous write (`priority::critical`) and sync (`priority::high`) requests into a bounded zero-alloc request pool.
- Bounce-buffered write submission for safe buffer lifetime management.
- Invoking completion callbacks outside the scheduler lock when requests finish.
- Clean worker shutdown draining queued operations.

## Build & Run

```bash
cmake -S . -B build/examples -G Ninja -DATLAS_BUILD_EXAMPLES=ON -DATLAS_BUILD_TESTS=OFF
cmake --build build/examples --target example_async_scheduler
./build/examples/examples/example_async_scheduler
```

## Expected Output

```text
[async_scheduler] completed 2 scheduled async requests
```
