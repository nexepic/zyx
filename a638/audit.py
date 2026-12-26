from pathlib import Path as P
import gzip,hashlib,json
for line in [*open('packed'),*open('restore')]:
 sha,f=line.split();assert hashlib.sha256(gzip.decompress(P(f+'.gz').read_bytes())).hexdigest()==sha
for p in sorted(P('.').glob('*.diag')):
 d={k:(int(a),int(b),int(c)) for _,k,a,b,c in map(str.split,p.read_text().splitlines())}
 n=2110 if '4096' in p.stem else 8254
 assert d['experimental.reused'][2]==n-2 and d['experimental.route_build'][2]==2 and d['experimental.actual'][2]==n+2
 assert d['logical_plan.selection.selected_rows'][2]==n
 print(p.stem,n,d['native_graph.read.adjacency_topology_scan_edges'][2],d['native_graph.read.edge_sorted_batch_entries'][2],d['native_btree.read.range_cursor_root_descent'][2],d['logical_plan.materialized_budget_peak_bytes'][0])
for f in ['matrix.log','dyn.log']:
 rows=list(map(json.loads,open(f)));c=0
 for i,x in enumerate(rows):
  if x[2][0]=='q' and x[0]=='tmp/small':
   a=rows[i-1];assert a[0].endswith('ctrlnative.run') and x[1:6]==a[1:6];c+=1
  if x[2][0]=='many' and f=='matrix.log':
   assert x[6].splitlines()[-2].split()[1:4]==['0','0','0']
 print(f,c)
assert sum(l.startswith('paired') and min(map(float,l.split()[2:]))>2 for l in open('against.log'))==4
for f in ['compare.log','compare2.log']:
 for l in open(f):
  if l.startswith('LIMIT'):print(l.strip())
