#!/usr/bin/env python3

# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

import argparse
from heapq import heapify, heapreplace
from itertools import combinations, product
from pathlib import Path
import subprocess

PACKAGE_SECONDS = {
    "./unit/geo": 156,
    "./integration/slotmigrate": 134,
    "./unit/type/hash": 129,
    "./unit/wait": 114,
    "./unit/type/list": 72,
    "./integration/replication": 48,
    "./unit/disk": 38,
    "./unit/type/set": 38,
    "./unit/type/strings": 29,
    "./unit/type/stream": 27,
    "./unit/type/zset": 26,
    "./unit/expire": 19,
}
DEFAULT_SECONDS = 5


def list_packages(gocase_dir: Path) -> list[str]:
    gocase_dir = gocase_dir.resolve()
    directories = subprocess.check_output(["go", "list", "-f", "{{.Dir}}", "./..."], cwd=gocase_dir, text=True)
    return [f"./{Path(directory).relative_to(gocase_dir).as_posix()}" for directory in directories.splitlines()]


def partition_packages(
    packages: list[str], shard_total: int, lanes: int = 1, shard_offsets: list[int] | None = None
) -> list[list[str]]:
    weights = {package: PACKAGE_SECONDS.get(package, DEFAULT_SECONDS) for package in packages}
    offsets = [0] * shard_total if shard_offsets is None else shard_offsets
    shards: list[list[str]] = [[] for _ in range(shard_total)]

    def package_order(package: str) -> tuple[int, str]:
        return -weights[package], package

    available = [(offset, index) for index, offset in enumerate(offsets) for _ in range(lanes)]
    heapify(available)
    for package in sorted(weights, key=package_order):
        load, index = available[0]
        shards[index].append(package)
        heapreplace(available, (load + weights[package], index))

    def finish_time(shard: list[str], index: int) -> int:
        loads = [offsets[index]] * lanes
        for package in shard:
            heapreplace(loads, loads[0] + weights[package])
        return max(loads)

    # Replay each changed shard in the same order that is passed to Go.
    finish_times = [finish_time(shard, index) for index, shard in enumerate(shards)]
    while True:
        best_time = max(finish_times)
        best_change = None
        for left, right in combinations(range(shard_total), 2):
            other_time = max(
                (time for index, time in enumerate(finish_times) if index not in (left, right)), default=0
            )
            if other_time >= best_time:
                continue
            # An absent package represents a one-way move instead of a swap.
            for outgoing, incoming in product([None, *shards[left]], [None, *shards[right]]):
                if outgoing is None and incoming is None:
                    continue
                new_left = [package for package in shards[left] if package != outgoing]
                new_right = [package for package in shards[right] if package != incoming]
                if incoming is not None:
                    new_left.append(incoming)
                    new_left.sort(key=package_order)
                if outgoing is not None:
                    new_right.append(outgoing)
                    new_right.sort(key=package_order)
                left_time = finish_time(new_left, left)
                right_time = finish_time(new_right, right)
                makespan = max(other_time, left_time, right_time)
                if makespan < best_time:
                    best_time = makespan
                    best_change = left, right, new_left, new_right, left_time, right_time

        if best_change is None:
            return shards
        left, right, shards_left, shards_right, left_time, right_time = best_change
        shards[left], shards[right] = shards_left, shards_right
        finish_times[left], finish_times[right] = left_time, right_time


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="List the Go packages assigned to a test shard.")
    parser.add_argument("--shard-index", type=int, required=True, help="1-based shard index")
    parser.add_argument("--shard-total", type=int, required=True, help="number of shards")
    parser.add_argument("--gocase-dir", type=Path, required=True, help="Go test module directory")
    parser.add_argument("--lanes", type=int, default=1, help="number of parallel Go packages per shard")
    parser.add_argument("--shard-offsets", help="comma-separated initial overhead in seconds for each shard")
    args = parser.parse_args(argv)
    if not 1 <= args.shard_index <= args.shard_total:
        parser.error("--shard-index must be between 1 and --shard-total")
    if args.lanes < 1:
        parser.error("--lanes must be at least 1")
    offsets = None
    if args.shard_offsets is not None:
        try:
            offsets = [int(offset) for offset in args.shard_offsets.split(",")]
        except ValueError:
            parser.error("--shard-offsets must contain only integers")
        if len(offsets) != args.shard_total or any(offset < 0 for offset in offsets):
            parser.error("--shard-offsets must contain one nonnegative offset per shard")

    packages = list_packages(args.gocase_dir)
    shards = partition_packages(packages, args.shard_total, args.lanes, offsets)
    for package in shards[args.shard_index - 1]:
        print(package)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
