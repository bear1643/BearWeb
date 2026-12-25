const target=process.argv[2], exprs=process.argv.slice(3);
const r=await fetch('http://127.0.0.1:9222/json/new?'+encodeURIComponent(target),{method:'PUT'});
const t=await r.json();
const ws=new WebSocket(t.webSocketDebuggerUrl);
let id=0; const pend=new Map();
const send=(m,p={})=>new Promise(res=>{const i=++id;pend.set(i,res);ws.send(JSON.stringify({id:i,method:m,params:p}))});
await new Promise(r=>ws.onopen=r);
ws.onmessage=e=>{const d=JSON.parse(e.data); if(d.id&&pend.has(d.id)){pend.get(d.id)(d);pend.delete(d.id)}};
await send('Runtime.enable');
await new Promise(r=>setTimeout(r,5000));
for(const ex of exprs){
  const d=await send('Runtime.evaluate',{expression:ex,returnByValue:true,awaitPromise:true});
  console.log('>', ex.slice(0,32), '=>', JSON.stringify(d.result?.result?.value ?? d.result?.exceptionDetails?.text ?? d.error));
}
await fetch('http://127.0.0.1:9222/json/close/'+t.id);
ws.close(); process.exit(0);
