"""FR-DATA-07. На развилке каждая оценка видит только своих предков."""
import hashlib
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from pathlib import Path

probe=Path(sys.argv[1]).resolve()
example=Path(sys.argv[2]).resolve()
with tempfile.TemporaryDirectory() as tmp:
    folder=Path(tmp)
    path=folder/"fork.sqlite"
    shutil.copyfile(example/"control-v1.sqlite",path)
    with sqlite3.connect(path) as db:
        db.execute("UPDATE metadata SET value='delivery' WHERE key='order'")
        db.execute("UPDATE metadata SET value='fork-test' WHERE key='version'")
        db.execute("CREATE TABLE rate_trades(number INTEGER,hash TEXT,log_index INTEGER,timestamp INTEGER,rate_wad TEXT)")
        n,h,t=db.execute("SELECT number,hash,timestamp FROM blocks ORDER BY number LIMIT 1").fetchone()
        db.execute("INSERT INTO rate_trades VALUES(?,?,?,?,?)",(n,h,0,t,str(10**18)))
        for suffix,rate in (("old",2),("new",3)):
            db.execute("INSERT INTO blocks VALUES(?,?,?,?)",(suffix,n+1,h,t+12))
            db.execute("INSERT INTO rate_trades VALUES(?,?,?,?,?)",(n+1,suffix,1,t+12,str(rate*10**18)))
    m=folder/"fork.manifest"
    m.write_text("schema=1\nversion=fork-test\nfile=fork.sqlite\nsha256="+hashlib.sha256(path.read_bytes()).hexdigest()+"\n")
    for suffix,values in (("old",["1","2"]),("new",["1","3"])):
        out=subprocess.check_output([str(probe),"rates",str(m),suffix,str(n+1),str(t+12)],text=True)
        assert out.split()==values,(suffix,out)
    with sqlite3.connect(path) as db:
        db.execute("UPDATE metadata SET value='historical' WHERE key='order'")
    m.write_text("schema=1\nversion=fork-test\nfile=fork.sqlite\nsha256="
                 + hashlib.sha256(path.read_bytes()).hexdigest() + "\n")
    fixed = subprocess.run([str(probe), "rates", str(m), "new", str(n + 1), str(t + 12)],
                           capture_output=True, text=True)
    assert fixed.returncode == 1 and "Противоречивые хеши" in fixed.stderr, fixed
