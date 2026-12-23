import {auth,type Capabilities} from '../toolApi'

export type IntegritySupport=NonNullable<Capabilities['integrityVerification']>
export type Issue={code:string;path:string;severity:'warning'|'difference'|'error'}
export interface Progress {
  verificationId:string;state:string;phase:string;sequence:number
  sourceEntries:string;destinationEntries:string;candidateFiles:string;comparedFiles:string
  sourceHashedBytes:string;destinationHashedBytes:string;errors:string;differences:string
}
export interface Report extends Omit<Progress,'verificationId'|'state'|'phase'|'sequence'> {
  version:1;algorithm:'sha256';result:'MATCH'|'DIFFERENT'|'INCOMPLETE';complete:boolean;truncated:boolean
  sourceFiles:string;destinationFiles:string;matchedFiles:string;missingFiles:string;extraFiles:string
  sizeMismatches:string;contentMismatches:string;linkMismatches:string;typeMismatches:string
  warnings:string;actualSha256?:string;issues:Issue[]
}
export const phases:Record<string,string>={SCANNING:'扫描目录',SELECTING:'选择同名文件',HASHING:'计算 SHA-256',COMPARING:'比较内容',RECHECKING:'复查文件和目录'}
export function supported(cap?:IntegritySupport){
  return cap?.version===1&&cap.algorithm==='sha256'&&cap.file&&cap.directory&&cap.links
}
const count=(v:unknown)=>typeof v==='string'&&/^(0|[1-9]\d{0,19})$/.test(v)
function counts(p:Report|Progress){
  return [p.sourceEntries,p.destinationEntries,p.candidateFiles,p.comparedFiles,p.sourceHashedBytes,
    p.destinationHashedBytes,p.differences,p.errors].every(count)
}
function validate(p:Progress,id?:string){
  if(!p||!counts(p)||!Number.isSafeInteger(p.sequence)||p.sequence<1||!Object.hasOwn(phases,p.phase)||
    !/^[0-9a-f]{32}$/.test(p.verificationId)||id&&id!==p.verificationId||
    !['RESERVED','RUNNING','CANCELLING','CANCELLED','COMPLETED','FAILED'].includes(p.state))throw new Error('核验状态无效')
  return p
}
export function checked(r:Report):Report{
  if(r?.version!==1||r.algorithm!=='sha256'||!counts(r)||r.complete!==(r.errors==='0')||
    r.result!==(!r.complete?'INCOMPLETE':r.differences==='0'?'MATCH':'DIFFERENT')||
    r.complete&&(!Number(r.sourceEntries)||r.comparedFiles!==r.candidateFiles)||
    ![r.matchedFiles,r.sourceFiles,r.destinationFiles,r.missingFiles,r.extraFiles,r.sizeMismatches,
      r.contentMismatches,r.typeMismatches,r.linkMismatches,r.warnings].every(count)||
    typeof r.truncated!=='boolean'||!Array.isArray(r.issues)||r.issues.length>1000||
    r.issues.some(i=>typeof i?.code!=='string'||typeof i.path!=='string'||!['warning','difference','error'].includes(i.severity)))
    throw new Error('未收到有效的核验报告')
  return r
}
export async function request(action:'open'|'run'|'status'|'cancel',body:object,signal?:AbortSignal,keepalive=false){
  const res=await fetch('/service/file/verify/'+action,{method:'POST',headers:{...auth(),'Content-Type':'application/json'},
    signal,keepalive,body:JSON.stringify(body),cache:'no-store',redirect:'error'})
  if(!res.ok)throw new Error(res.status===503?'核验名额已满或服务暂不可用':res.status===401?'请重新登录':'核验请求失败，请检查路径和权限（HTTP '+res.status+'）')
  return res.json()
}
export async function open(){
  const p=validate(await request('open',{},AbortSignal.timeout(15000)))
  if(p.state!=='RESERVED')throw new Error('无法预约核验')
  return p
}
export function observe(id:string,signal:AbortSignal,wss:boolean,apply:(p:Progress)=>void){
  let timer:number|undefined,ws:WebSocket|undefined,last=0
  function update(p:Progress){
    if(!signal.aborted&&validate(p,id).sequence>last){last=p.sequence;apply(p)}
  }
  signal.addEventListener('abort',()=>{clearTimeout(timer);ws?.close()},{once:true})
  async function poll(){
    if(signal.aborted)return
    try{update(await request('status',{verificationId:id},AbortSignal.any([signal,AbortSignal.timeout(5000)])))}catch{}
    if(!signal.aborted)timer=window.setTimeout(poll,1500)
  }
  async function connect(){
    if(!wss)return poll()
    try{
      const login=auth()
      const ticket=await fetch('/service/websocket/ticket',{method:'POST',headers:{...login,'Content-Type':'application/json'},
        body:'{}',signal:AbortSignal.any([signal,AbortSignal.timeout(5000)]),redirect:'error',cache:'no-store'})
      if(!ticket.ok)throw new Error()
      if(signal.aborted)return
      auth()
      const socket=ws=new WebSocket('wss://'+location.host+'/webSocket/transferTasks/websocket')
      function watchdog(){clearTimeout(timer);timer=window.setTimeout(()=>socket.close(),25000)}
      watchdog()
      socket.onopen=()=>{if(!signal.aborted)socket.send(JSON.stringify({action:'subscribeIntegrity',version:1,verificationId:id,username:login.username}))}
      socket.onmessage=event=>{
        try{
          if(typeof event.data!=='string'||event.data.length>16384)throw new Error()
          const p=JSON.parse(event.data)
          watchdog()
          if(p.type==='heartbeat')return
          if(p.type!=='integrity')throw new Error()
          update(p)
        }catch{socket.close()}
      }
      socket.onclose=()=>{clearTimeout(timer);void poll()}
    }catch{void poll()}
  }
  void connect()
}
