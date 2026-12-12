import json, io, sys

d = json.load(io.open('tools/minecraft-data_1.21.120_protocol.json', encoding='utf-8'))
t = d['types']

print('packet_disconnect raw =', str(t.get('packet_disconnect'))[:300])
print()

# 找到 value 里含 unexpected_packet 的映射表，打印 40..60 区间
def find(o, path=''):
    if isinstance(o, dict):
        mp = o.get('mappings')
        if isinstance(mp, dict) and any('unexpected_packet' == str(v) for v in mp.values()):
            print('映射表 @', path, ' 类型:', o.get('type'))
            for k in sorted(mp, key=lambda x: int(x)):
                if 40 <= int(k) <= 60:
                    print('   ', k, '=', mp[k])
            print('   (总条数', len(mp), ')')
        for k, v in o.items():
            find(v, path + '/' + str(k))
    elif isinstance(o, list):
        for i, v in enumerate(o):
            find(v, path + '[' + str(i) + ']')

find(t)
