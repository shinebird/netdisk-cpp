import {Prefix} from './prefix'

export type Request =
  | {op:'restore';file:File;end:number;step:number}
  | {op:'prepare';file:File;offset:number;length:number}
  | {op:'accept';end:number;digest:string}

const send = (data:unknown,transfer:Transferable[]=[]) => self.postMessage(data,{transfer})
let hash = new Prefix()
async function read(file:File,start:number,end:number) {
  const buffer = await file.slice(start,end).arrayBuffer()
  if(buffer.byteLength!==end-start)throw new Error('本地文件已变化，请重新选择原文件')
  return buffer
}

// The caller serializes all requests. Neither hash state nor file bytes go to storage.
self.onmessage = async ({data:r}:MessageEvent<Request>)=>{
  try {
    if(r.op==='restore'){
      hash=new Prefix()
      while(hash.offset<r.end){
        hash.restore(new Uint8Array(await read(r.file,hash.offset,Math.min(r.end,hash.offset+r.step))))
        send({progress:hash.offset})
      }
      send({digest:hash.digest()})
    }else if(r.op==='prepare'){
      if(hash.offset!==r.offset)throw new Error('本地校验位置错误')
      const buffer=await read(r.file,r.offset,r.offset+r.length)
      send({...await hash.prepare(buffer),buffer},[buffer])
    }else{
      hash.accept(r.end,r.digest)
      send({})
    }
  }catch(e){
    send({error:e instanceof DOMException?'读取或校验失败，请重新选择原文件':String(e instanceof Error?e.message:e)})
  }
}
