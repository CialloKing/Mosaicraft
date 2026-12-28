"""Compare equal-size LRU and farthest-next-use on an output cache access trace."""

import argparse
import heapq
import json
from collections import OrderedDict
from pathlib import Path


def replay(ids, capacity):
    next_use = [len(ids)] * len(ids)
    positions = {}
    for i in range(len(ids) - 1, -1, -1):
        next_use[i] = positions.get(ids[i], len(ids))
        positions[ids[i]] = i

    lru = OrderedDict()
    future = set()
    farthest = []
    lru_misses = future_misses = 0
    for i, (asset, next_index) in enumerate(zip(ids, next_use)):
        lru_misses += asset not in lru
        future_misses += asset not in future
        lru.pop(asset, None)
        if not capacity or next_index == len(ids):
            future.discard(asset)
            continue
        lru[asset] = None
        if len(lru) > capacity:
            lru.popitem(last=False)
        future.add(asset)
        heapq.heappush(farthest, (-next_index, asset))
        if len(future) > capacity:
            # A prior heap entry expires when its predicted access has occurred.
            while -farthest[0][0] <= i or farthest[0][1] not in future:
                heapq.heappop(farthest)
            _, victim = heapq.heappop(farthest)
            future.remove(victim)
    return dict(capacity=capacity, accesses=len(ids), lruMisses=lru_misses, farthestMisses=future_misses)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('--budget-mib', type=int, help='override the recorded cache budget')
    args = parser.parse_args()
    with args.trace.open() as trace:
        tile_bytes, budget = map(int, trace.readline().split())
        ids = [int(line) for line in trace]
    if args.budget_mib is not None:
        budget = args.budget_mib * 1024 ** 2
    if tile_bytes <= 0 or budget < 0:
        parser.error('tile bytes must be positive and the budget must be nonnegative')
    # Model requests sequentially in observed lock-acquisition order. Overlapping
    # loads are measured by the renderer, since another policy changes their timing.
    print(json.dumps(replay(ids, budget // tile_bytes)))


if __name__ == '__main__':
    main()
