# -*- coding: utf-8 -*-
"""blob hash 数据结构占位。"""

from dataclasses import dataclass


@dataclass(frozen=True)
class SubChunkPos:
    x: int = 0
    y: int = 0
    z: int = 0


@dataclass(frozen=True)
class HashWithPosition:
    hash: bytes = b""
    pos: SubChunkPos = None


@dataclass(frozen=True)
class PayloadByHash:
    hash: bytes = b""
    payload: bytes = b""


__all__ = ["HashWithPosition", "PayloadByHash", "SubChunkPos"]
