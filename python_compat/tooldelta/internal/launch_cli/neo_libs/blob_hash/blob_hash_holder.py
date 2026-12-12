# -*- coding: utf-8 -*-
"""BlobHashHolder 兼容占位。"""


class BlobHashHolder(object):
    """记录 blob hash 到数据的映射（占位实现）。"""

    def __init__(self, *args, **kwargs):
        self._data = {}

    def add(self, hash_value=None, data=None, *args, **kwargs):
        if hash_value is not None:
            self._data[hash_value] = data
        return hash_value

    def get(self, hash_value, default=None):
        return self._data.get(hash_value, default)

    def remove(self, hash_value):
        return self._data.pop(hash_value, None)

    def clear(self):
        self._data.clear()

    def __len__(self):
        return len(self._data)
