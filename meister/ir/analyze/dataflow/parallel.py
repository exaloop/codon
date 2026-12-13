# Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

from concurrent.futures import ThreadPoolExecutor
from os import process_cpu_count
import sys


def analyze_graphs(jobs, threads):
    # Each job reads a frozen graph and writes only its own inspector.
    if len(jobs) < 64 or threads == 1 or sys._is_gil_enabled():
        for job in jobs:
            job.analyze()
        return

    def analyze_chunk(chunk):
        for job in chunk:
            job.analyze()

    chunks = [jobs[start:start + 8] for start in range(0, len(jobs), 8)]
    cores = process_cpu_count() or 1
    with ThreadPoolExecutor(max_workers=min(threads or cores, cores, len(chunks))) as pool:
        for _ in pool.map(analyze_chunk, chunks):
            pass
