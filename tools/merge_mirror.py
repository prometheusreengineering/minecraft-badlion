import json, re

def inner_array(src):
    i=src.index('"cosmetics"'); i=src.index('[',i)
    depth=0;j=i;instr=False;esc=False
    while j<len(src):
        c=src[j]
        if instr:
            if esc:esc=False
            elif c=='\\':esc=True
            elif c=='"':instr=False
        else:
            if c=='"':instr=True
            elif c=='[':depth+=1
            elif c==']':
                depth-=1
                if depth==0:break
        j+=1
    return src[i+1:j]

def split_items(arr):
    items=[];depth=0;instr=False;esc=False;start=None
    for k,c in enumerate(arr):
        if instr:
            if esc:esc=False
            elif c=='\\':esc=True
            elif c=='"':instr=False
        else:
            if c=='"':instr=True
            elif c=='{':
                if depth==0:start=k
                depth+=1
            elif c=='}':
                depth-=1
                if depth==0:items.append(arr[start:k+1])
    return items

def first_id(obj):
    m=obj.find('"cosmeticId"');p=m+12
    while obj[p] in ': "':p+=1
    j=p
    while j<len(obj) and obj[j].isdigit():j+=1
    return int(obj[p:j])

def strip_active(obj):
    return re.sub(r',?"active":(?:true|false)','',obj)

def build(catalog, real, equipped):
    cat_items=split_items(inner_array(catalog))
    cat_ids=set(first_id(o) for o in cat_items)
    out=[]
    for o in cat_items:
        if first_id(o) in equipped: o='{"active":true,'+o[1:]
        out.append(o)
    for o in split_items(inner_array(real)):
        cid=first_id(o)
        if cid in cat_ids: continue
        o=strip_active(o)
        if cid in equipped: o='{"active":true,'+o[1:]
        out.append(o)
    return '{"cosmetics":['+','.join(out)+']}'

cat=open(r'C:\badlion-probe\catalog.json',encoding='utf-8').read()
real=open(r'C:\badlion-dump\avail_ret_1.json',encoding='utf-8').read()
equipped={101,1438,169,11}
res=build(cat,real,equipped)
d=json.loads(res)
ids=[c['cosmeticId'] for c in d['cosmetics']]
act=sorted(c['cosmeticId'] for c in d['cosmetics'] if c.get('active') is True)
from collections import Counter
dups={k:v for k,v in Counter(ids).items() if v>1}
print("parses OK, total items:",len(ids))
print("has 1438 (real-owned unique):", 1438 in ids)
print("has 169 (real-owned unique):", 169 in ids)
print("active:",act," expected:",sorted(equipped))
print("duplicate ids:",dups if dups else "none")
