# MIT License
#
# Copyright (c) 2025 Huawei Technologies Co., Ltd. All rights reserved.
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
#
"""Posix GC time under hotness load.

Measures how long GC takes to bring the store below its trigger while hotness
keeps touching files, so builds can be compared under the same load.

Why it matters. On some mounts (dtfs, for one) a utime invalidates the file's
cached attributes, so the next stat goes to the server and costs ~30x more.
GC stats every file when it collects. Faster hotness touches more files between
GC rounds, so more of GC's stats are the slow kind. The mtime re-check adds one
more stat per victim before it deletes it.

How it works. The test writes empty files straight into the store layout, each
with a distinct old mtime, and fills the store above the GC trigger. Two stores
share the backend, like a worker and a scheduler:
  store A  GC off, hotness on. A thread calls prefetch() on a random hot_ratio
           of the blocks at touch_rate blocks/s, so they keep getting touched.
  store B  GC on. Created after warmup_second, so GC starts while the hot files
           are already being touched.
Hot files keep getting new mtimes, so GC deletes the other files; the load only
changes how expensive GC's stats are and how busy the mount is.

What it reports:
  hot_fresh_5s  share of hot files whose mtime is under 5s old when GC starts,
      on the file system's clock. Older builds drop touches they cannot keep
      up with, so this shows how much of the offered load really landed.
  hot_deleted  hot files GC deleted. A build that drops touches leaves hot
      files with their old mtime, and GC deletes them as cold.
  stat_hot_us / stat_cold_us  average stat on 1000 hot and 1000 cold files,
      measured right before GC starts. A large gap means utime made stat slow.
      Every file is stat'ed once when it is created, so a slow stat_cold_us
      means the mount dropped those cached attributes before GC started.
  gc_time_coarse  from creating store B until the file count stopped falling,
      polled once a second. Use the store log for the exact time:
      "GC sampling ... trigger=true" to "GC completed".

Run each build with touch_rate = 0 (GC alone) and with the default load.

With cleanup = True the test works in a new subdirectory of storage_backend and
removes only that subdirectory at the end, so existing data is left alone.
With cleanup = False it uses storage_backend itself, which must then be missing
or empty, and keeps the files.

Edit the parameters below, or override any of them on the command line.
"""
import argparse
import os
import random
import secrets
import shutil
import sys
import tempfile
import threading
import time

from ucm.store.factory_v1 import UcmConnectorFactoryV1, UcmKVStoreBaseV1

# -- what to run ------------------------------------------------------------
storage_backend = "/mnt/data"
cleanup = True  # True: work in a new subdirectory and remove it at the end

# -- store config -----------------------------------------------------------
block_size = 16384
data_dir_shard_bytes = 2  # shard dir name length; 0 puts every file under data/
posix_capacity_gb = 4  # max files = capacity / block_size, 262144 at 4GB/16KB
posix_gc_precise_mode = True
posix_gc_concurrency = 16
posix_gc_check_interval_sec = 2
posix_hotness_concurrency = 32  # store A's utime workers; older builds ignore it

# -- workload ---------------------------------------------------------------
fill_ratio = 0.9  # files to create, as a share of max files; above 0.7
hot_ratio = 0.5  # share of the files store A keeps touching
touch_rate = 50000  # blocks/s passed to prefetch(); 0 runs GC with no load
prefetch_batch = 1024  # block ids per prefetch() call
warmup_second = 10.0  # touch load runs this long before GC starts
timeout_second = 600.0  # give up if GC has not finished by then

# GC settings the test depends on. The trigger decides how many files to
# create and when GC is done.
GC_TRIGGER_RATIO = 0.7
GC_RECYCLE_PERCENT = 0.1
STAT_SAMPLE = 1000
FRESH_SECOND = 5

# Directory the stores actually use; set by prepare_backend().
backend_dir = None


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--storage-backend", default=storage_backend)
    parser.add_argument(
        "--cleanup", action=argparse.BooleanOptionalAction, default=cleanup
    )
    parser.add_argument("--block-size", type=int, default=block_size)
    parser.add_argument(
        "--data-dir-shard-bytes", type=int, default=data_dir_shard_bytes
    )
    parser.add_argument("--posix-capacity-gb", type=int, default=posix_capacity_gb)
    parser.add_argument(
        "--posix-gc-precise-mode",
        action=argparse.BooleanOptionalAction,
        default=posix_gc_precise_mode,
    )
    parser.add_argument(
        "--posix-gc-concurrency", type=int, default=posix_gc_concurrency
    )
    parser.add_argument(
        "--posix-gc-check-interval-sec", type=int, default=posix_gc_check_interval_sec
    )
    parser.add_argument(
        "--posix-hotness-concurrency", type=int, default=posix_hotness_concurrency
    )
    parser.add_argument("--fill-ratio", type=float, default=fill_ratio)
    parser.add_argument("--hot-ratio", type=float, default=hot_ratio)
    parser.add_argument("--touch-rate", type=int, default=touch_rate)
    parser.add_argument("--prefetch-batch", type=int, default=prefetch_batch)
    parser.add_argument("--warmup-second", type=float, default=warmup_second)
    parser.add_argument("--timeout-second", type=float, default=timeout_second)
    return parser.parse_args(argv)


def apply_args(args):
    global storage_backend
    global cleanup
    global block_size
    global data_dir_shard_bytes
    global posix_capacity_gb
    global posix_gc_precise_mode
    global posix_gc_concurrency
    global posix_gc_check_interval_sec
    global posix_hotness_concurrency
    global fill_ratio
    global hot_ratio
    global touch_rate
    global prefetch_batch
    global warmup_second
    global timeout_second

    storage_backend = os.path.abspath(args.storage_backend)
    cleanup = args.cleanup
    block_size = args.block_size
    data_dir_shard_bytes = args.data_dir_shard_bytes
    posix_capacity_gb = args.posix_capacity_gb
    posix_gc_precise_mode = args.posix_gc_precise_mode
    posix_gc_concurrency = args.posix_gc_concurrency
    posix_gc_check_interval_sec = args.posix_gc_check_interval_sec
    posix_hotness_concurrency = args.posix_hotness_concurrency
    fill_ratio = args.fill_ratio
    hot_ratio = args.hot_ratio
    touch_rate = args.touch_rate
    prefetch_batch = args.prefetch_batch
    warmup_second = args.warmup_second
    timeout_second = args.timeout_second


def create_store(gc: bool) -> UcmKVStoreBaseV1:
    module_path = "ucm.store.pipeline.connector"
    class_name = "UcmPipelineStore"
    config = {}
    config["store_pipeline"] = "Posix"
    config["storage_backends"] = [backend_dir]
    config["tensor_size"] = block_size
    config["shard_size"] = block_size
    config["block_size"] = block_size
    config["posix_io_engine"] = "psync"
    config["io_direct"] = False
    config["device_id"] = -1
    config["data_dir_shard_bytes"] = data_dir_shard_bytes
    config["posix_hotness_enable"] = True
    if gc:
        # Store B only runs GC; nobody calls prefetch() on it.
        config["posix_hotness_concurrency"] = 1
        config["posix_gc_enable"] = True
        config["posix_capacity_gb"] = posix_capacity_gb
        config["posix_gc_trigger_threshold_ratio"] = GC_TRIGGER_RATIO
        config["posix_gc_recycle_percent"] = GC_RECYCLE_PERCENT
        config["posix_gc_precise_mode"] = posix_gc_precise_mode
        config["posix_gc_concurrency"] = posix_gc_concurrency
        config["posix_gc_check_interval_sec"] = posix_gc_check_interval_sec
        # One GC instance only, so skip the cross-instance lock and its files.
        config["posix_gc_cross_instance_lock"] = False
    else:
        config["posix_hotness_concurrency"] = posix_hotness_concurrency
        config["posix_gc_enable"] = False
    return UcmConnectorFactoryV1.create_connector(class_name, config, module_path)


def prepare_backend():
    global backend_dir
    if cleanup:
        os.makedirs(storage_backend, exist_ok=True)
        backend_dir = tempfile.mkdtemp(prefix="ucm_gc_perf_", dir=storage_backend)
    else:
        if os.path.exists(storage_backend) and os.listdir(storage_backend):
            sys.exit(
                f"backend {storage_backend} is not empty; use cleanup = True "
                "to work in a subdirectory, or pick a new or empty directory"
            )
        os.makedirs(storage_backend, exist_ok=True)
        backend_dir = storage_backend
    print(f"working in {backend_dir}", flush=True)
    if data_dir_shard_bytes == 0:
        os.makedirs(os.path.join(backend_dir, "data"))
        return
    for i in range(16**data_dir_shard_bytes):
        os.makedirs(os.path.join(backend_dir, f"{i:0{data_dir_shard_bytes}x}"))


def file_path(block_id):
    name = block_id.hex()
    shard = name[:data_dir_shard_bytes] if data_dir_shard_bytes > 0 else "data"
    return os.path.join(backend_dir, shard, name)


def create_files(count, first_mtime_ns):
    """Creates empty block files, each with its own mtime, 1s apart."""
    ids = []
    for i in range(count):
        block_id = secrets.token_bytes(16)
        path = file_path(block_id)
        with open(path, "wb"):
            pass
        mtime = first_mtime_ns + i * 10**9
        os.utime(path, ns=(mtime, mtime))
        # Setting the mtime is itself a utime, which on some mounts leaves the
        # next stat slow. Stat once now so every file starts with cached
        # attributes, like a file nobody has touched in a while.
        os.stat(path)
        ids.append(block_id)
    return ids


def count_block_files():
    total = 0
    for shard in os.scandir(backend_dir):
        if not shard.is_dir():
            continue
        for entry in os.scandir(shard.path):
            if len(entry.name) == 32 and not entry.name.startswith("."):
                total += 1
    return total


def server_now_ns():
    """Current time on the file system's clock, which can differ from ours."""
    probe = os.path.join(backend_dir, ".clock_probe")
    with open(probe, "wb"):
        pass
    os.utime(probe)
    now = os.stat(probe).st_mtime_ns
    os.remove(probe)
    return now


def sample_stats(block_ids):
    """Returns the average stat time in us and the mtimes it read."""
    mtimes = []
    tp = time.perf_counter_ns()
    for block_id in block_ids:
        try:
            mtimes.append(os.stat(file_path(block_id)).st_mtime_ns)
        except OSError:
            pass
    cost = (time.perf_counter_ns() - tp) / max(len(block_ids), 1) / 1e3
    return cost, mtimes


def run():
    prepare_backend()
    max_files = posix_capacity_gb * 1024**3 // block_size
    total = int(max_files * fill_ratio)
    trigger = int(max_files * GC_TRIGGER_RATIO)
    if total <= trigger:
        sys.exit(f"fill_ratio must be above the GC trigger ratio {GC_TRIGGER_RATIO}")

    # Mtimes run in creation order and ids are random, so the hot set spreads
    # evenly over old and new files.
    base_ns = time.time_ns() - 30 * 86400 * 10**9
    print(f"creating {total} files (max {max_files}, GC trigger {trigger}) ...",
          flush=True)
    tp = time.perf_counter()
    ids = create_files(total, base_ns)
    print(f"created in {time.perf_counter() - tp:.1f}s", flush=True)
    hot_ids = random.sample(ids, int(total * hot_ratio))
    hot_set = set(hot_ids)
    cold_ids = [b for b in ids if b not in hot_set]

    stop = threading.Event()
    sent = [0]
    store_a = create_store(gc=False)

    def touch_loop():
        if touch_rate <= 0 or not hot_ids:
            return
        interval = prefetch_batch / touch_rate
        begin = 0
        next_t = time.perf_counter()
        while not stop.is_set():
            batch = hot_ids[begin : begin + prefetch_batch]
            begin += prefetch_batch
            if begin >= len(hot_ids):
                begin = 0
            store_a.prefetch(batch)
            sent[0] += len(batch)
            next_t += interval
            now = time.perf_counter()
            if next_t > now:
                time.sleep(next_t - now)
            elif now - next_t > 1.0:
                next_t = now  # fell behind; do not burst to catch up

    toucher = threading.Thread(target=touch_loop, daemon=True)
    toucher.start()
    time.sleep(warmup_second)

    # Hot files the store really touched lately. Older builds drop touches
    # they cannot keep up with, so this can be far below what was offered.
    now_ns = server_now_ns()
    hot_sample = random.sample(hot_ids, min(STAT_SAMPLE, len(hot_ids)))
    cold_sample = random.sample(cold_ids, min(STAT_SAMPLE, len(cold_ids)))
    stat_hot, hot_mtimes = sample_stats(hot_sample)
    stat_cold, _ = sample_stats(cold_sample)
    fresh = sum(1 for m in hot_mtimes if m >= now_ns - FRESH_SECOND * 10**9)
    hot_fresh = fresh / max(len(hot_mtimes), 1)
    sent_before_gc = sent[0]

    tp = time.perf_counter()
    store_b = create_store(gc=True)
    stable, last = 0, None
    last_change = tp
    finished = False
    while time.perf_counter() - tp < timeout_second:
        time.sleep(1)
        now = count_block_files()
        if now != last:
            last_change = time.perf_counter()
            stable = 0
        else:
            stable += 1
        last = now
        if now <= trigger and stable >= 3:
            finished = True
            break
    gc_time = last_change - tp
    gc_wall = time.perf_counter() - tp
    stop.set()
    toucher.join()
    touches_during_gc = sent[0] - sent_before_gc
    del store_b
    del store_a

    remaining = count_block_files()
    hot_deleted = sum(1 for b in hot_ids if not os.path.exists(file_path(b)))
    mode = "precise" if posix_gc_precise_mode else "performance"
    print(f"gc_mode             : {mode}")
    print(f"files_before        : {total}")
    print(f"files_after         : {remaining}")
    print(f"deleted             : {total - remaining}")
    print(f"hot_files           : {len(hot_ids)}")
    print(f"hot_deleted         : {hot_deleted}")
    print(f"touch_rate          : {touch_rate} blocks/s offered")
    print(f"touches_during_gc   : {touches_during_gc} offered")
    print(f"hot_fresh_{FRESH_SECOND}s        : {hot_fresh:.0%} of hot files touched "
          f"in the {FRESH_SECOND}s before GC")
    print(f"stat_hot_us         : {stat_hot:.1f}")
    print(f"stat_cold_us        : {stat_cold:.1f}")
    print(f"gc_time_coarse      : {gc_time:.1f}s   (+-1s; exact time is in the log)")
    if not finished:
        print(f"\nWARN: GC did not get below the trigger within {timeout_second}s "
              f"({gc_wall:.0f}s waited).")
    if total == remaining:
        print("\nWARN: GC deleted nothing; check the GC logs and parameters.")


if __name__ == "__main__":
    os.environ.setdefault("UC_LOGGER_LEVEL", "info")
    apply_args(parse_args())
    try:
        run()
    finally:
        # Only the subdirectory this run created is removed.
        if cleanup and backend_dir and backend_dir != storage_backend:
            shutil.rmtree(backend_dir, ignore_errors=True)
