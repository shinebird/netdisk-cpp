import {auth} from '../toolApi'

export type Kind='source'|'upload'|'extract'
export interface Snapshot {
  preflightId:string; kind:Kind; sequence:string; phase:string
  state:'RESERVED'|'RUNNING'|'CANCELLING'|'CANCELLED'|'COMPLETED'|'FAILED'
  enumerated:string; scanned:string; checked:string; files:string; directories:string
  symbolicLinks:string; hardLinks:string; logicalBytes:string; payloadBytes:string
  candidateFiles?:string;candidateBytes?:string;comparedFiles?:string;sourceHashedBytes?:string;destinationHashedBytes?:string
  errors:string; warnings:string; remoteUnconfirmed:boolean
}
export const phases:Record<string,string>={
  scanning:'扫描文件',comparing:'比较文件',signing:'生成块签名',matching:'匹配旧块',estimating:'估算流量与空间',validating:'复核预检结果',
  selecting_candidates:'筛选同名文件',hashing_source:'读取源文件',hashing_destination:'读取目标文件',comparing_content:'比较内容',
  preparing:'准备预检',indexing_links:'建立链接索引',resolving_links:'解析链接',
  enumerating:'扫描源目录',checking_destination:'核对目标',finalizing:'汇总结果'
}
const terminal=(p:Snapshot)=>['COMPLETED','CANCELLED','FAILED'].includes(p.state)
function validate(p:Snapshot,kind:Kind,id?:string){
  if(!p||p.kind!==kind||!p.preflightId?.match(/^[a-f0-9]{32}$/)||id&&p.preflightId!==id||
    !Object.hasOwn(phases,p.phase)||typeof p.remoteUnconfirmed!=='boolean'||
    !['RESERVED','RUNNING','CANCELLING','CANCELLED','COMPLETED','FAILED'].includes(p.state)||
    ![p.sequence,p.enumerated,p.scanned,p.checked,p.files,p.directories,p.symbolicLinks,p.hardLinks,
      p.logicalBytes,p.payloadBytes,p.errors,p.warnings,...(p.candidateFiles===undefined?[]:[p.candidateFiles,p.candidateBytes,p.comparedFiles,p.sourceHashedBytes,p.destinationHashedBytes])].every(n=>typeof n==='string'&&/^\d{1,20}$/.test(n)))throw new Error()
  return p
}
async function control(action:'open'|'status'|'cancel',kind:Kind,id?:string,signal?:AbortSignal){
  const response=await fetch('/service/file/archive/preflight/'+action,{
    method:'POST',cache:'no-store',redirect:'error',keepalive:action==='cancel',
    headers:{...auth(),'Content-Type':'application/json'},body:JSON.stringify(id?{preflightId:id}:{kind}),
    signal:signal?AbortSignal.any([signal,AbortSignal.timeout(4000)]):AbortSignal.timeout(4000)
  })
  if(!response.ok)throw new Error()
  return validate(await response.json(),kind,id)
}
export async function openPreflight(kind:Kind){
  const p=await control('open',kind)
  if(p.state!=='RESERVED')throw new Error()
  return p
}
export async function stopPreflight(open:Promise<Snapshot>){
  const {kind,preflightId:id}=await open
  let p=await control('cancel',kind,id)
  for(let n=0;n<6&&!terminal(p);n++){
    await new Promise(resolve=>setTimeout(resolve,300))
    p=await control('status',kind,id)
  }
  if(!terminal(p)||p.remoteUnconfirmed)throw new Error()
  return p.state
}
export function observePreflight(initial:Snapshot,signal:AbortSignal,wss:boolean,
                                 apply:(p:Snapshot)=>void,offline:(value:boolean)=>void){
  const {kind,preflightId:id}=initial
  let last=BigInt(initial.sequence),socket:WebSocket|undefined,timer:number|undefined,ended=false
  function close(){
    ended=true
    clearTimeout(timer)
    socket?.close()
  }
  signal.addEventListener('abort',close,{once:true})
  function update(p:Snapshot){
    if(ended||BigInt(p.sequence)<=last)return
    last=BigInt(p.sequence)
    apply(p)
    if(terminal(p))close()
  }
  async function poll(){
    if(ended)return
    offline(true)
    try{update(await control('status',kind,id,signal))}catch{}
    if(!ended)timer=window.setTimeout(poll,1500)
  }
  async function connect(){
    if(!wss)return poll()
    try{
      const login=auth()
      const ticket=await fetch('/service/websocket/ticket',{
        method:'POST',headers:{...login,'Content-Type':'application/json'},body:'{}',
        signal:AbortSignal.any([signal,AbortSignal.timeout(5000)]),redirect:'error',cache:'no-store'
      })
      if(!ticket.ok)throw new Error()
      if(ended)return
      auth()
      const ws=socket=new WebSocket('wss://'+location.host+'/webSocket/transferTasks/websocket')
      function watchdog(){
        clearTimeout(timer)
        timer=window.setTimeout(()=>ws.close(),25000)
      }
      watchdog()
      ws.onopen=()=>{
        if(!ended)ws.send(JSON.stringify({action:'subscribePreflight',preflightId:id,version:1,username:login.username}))
      }
      ws.onmessage=event=>{
        if(ended)return
        try{
          if(typeof event.data!=='string'||event.data.length>16384)throw new Error()
          const p=JSON.parse(event.data)
          watchdog()
          if(p.type==='heartbeat')return
          if(p.type!=='preflight')throw new Error()
          update(validate(p,kind,id))
        }catch{ws.close()}
      }
      ws.onclose=()=>{clearTimeout(timer);void poll()}
    }catch{void poll()}
  }
  void connect()
}
