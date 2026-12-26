exec(open('../a603/audit').read().split('sig=')[0])
original=x
original_bytes=buf
current, backup=load(P('isolated.native'))
assert (current[0],backup[0])==(50,49)
assert current[9][167][-1]!=2 and 167 not in current[6] and 166 in current[6]
assert not any(f//32==167 for f in live(current)|live(backup))
assert current[14].keys()==original[14].keys()
changed=[]
for pid in original[14]:
 a=original[14][pid]
 b=current[14][pid]
 if a!=b:
  assert a//32==167 and b//32==11
  changed.append(pid)
 elif a in live(original):
  assert original_bytes[a*4096:(a+1)*4096]==F(b),pid
assert sorted(changed)==list(range(3814,3819))
diff=[i for i in range(len(buf)//4096) if F(i)!=original_bytes[i*4096:(i+1)*4096]]
print('current/backup',current[0],backup[0],'moved',sorted(changed),'distinct changed frames',len(diff))
print('unique catalog slots',current[9][11],current[9][167])
print('EOF',len(buf),'live business frames',len(live(current)))
