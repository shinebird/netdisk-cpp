import {auth,parseCapabilities} from '../toolApi'

const root='/service/file/uploads/'
const errors:Record<number,string>={
  400:'上传参数无效',401:'登录已失效，请用原账号重新登录',403:'上传未启用或没有权限',
  404:'找不到上传会话',409:'会话或目标文件已变化，请核对后重试',410:'上传会话已过期',
  422:'文件校验失败，请核对原文件',429:'上传配额或并发数已达上限'
}
export class UploadError extends Error {
  constructor(readonly status:number,readonly detail=''){
    super(errors[status] || (status?'上传服务异常（HTTP '+status+'）':'网络中断或请求超时'))
  }
  get transient(){return !this.status||this.status===408||this.status>=500||this.detail==='Upload busy'}
}
export function headers(owner:string){
  const credentials=auth()
  if(!credentials.Token||credentials.username!==owner)throw new UploadError(401)
  return credentials
}

async function json(response:Response){
  if(!response.ok){
    const data=await response.json().catch(()=>null)
    throw new UploadError(response.status,data?.error)
  }
  return response.json()
}

export async function discover(owner:string) {
  const response=await fetch('/service/capabilities',{headers:headers(owner),cache:'no-store',
    redirect:'error',signal:AbortSignal.timeout(15000)})
  if(response.status===404)return
  const caps=parseCapabilities(await json(response))
  if(!caps)throw new Error('无法识别服务器的上传能力')
  const step=caps.resumableUpload?.checkpointBytes
  if('resumableUpload' in caps && (!step||!Number.isSafeInteger(step)||step<1||step>8*1024*1024))
    throw new Error('服务器的分段大小不受支持')
  return caps
}

export interface Receipt {
  uploadId:string
  bytesWritten:string
  sha256:string
  committedAtMs:number
}
export interface Session {
  uploadId:string
  state:'OPEN'|'WRITING'|'VERIFYING'|'PUBLISHING'|'IN_DOUBT'|'READY'|'COMMITTED'|'ABORTED'|'EXPIRED'
  directory:string
  fileName:string
  fileSize:string
  committedOffset:string
  prefixSha256:string
  verifiedBytes:string
  expiresAtMs:number
  receipt?:Receipt
}
export function validate(s:Session) {
  const size=Number(s.fileSize), offset=Number(s.committedOffset)
  if(!/^[0-9a-f]{32}$/.test(s.uploadId)||!/^[0-9a-f]{64}$/.test(s.prefixSha256)||
    !Number.isSafeInteger(size)||String(size)!==s.fileSize||
    !Number.isSafeInteger(offset)||String(offset)!==s.committedOffset||offset<0||offset>size||
    !s.fileName||!s.directory||!Number.isSafeInteger(s.expiresAtMs))
    throw new Error('服务器返回了无效的上传记录')
  return s
}

interface Results {
  begin:Session
  status:Session
  list:{uploads:Session[];nextId:string}
  commit:Receipt
  abort:Session
}
export async function control<K extends keyof Results>(owner:string,op:K,data:object,signal:AbortSignal):Promise<Results[K]> {
  const requestHeaders={...headers(owner),'Content-Type':'application/json'}
  try{
    return await json(await fetch(root+op,{method:'POST',cache:'no-store',redirect:'error',
      signal:AbortSignal.any([signal,AbortSignal.timeout(60000)]),
      headers:requestHeaders,body:JSON.stringify(data)}))
  }catch(e){
    signal.throwIfAborted()
    if(e instanceof UploadError)throw e
    throw new UploadError(0)
  }
}

export function send(owner:string,url:string,body:File|ArrayBuffer,extra:Record<string,string>,
                     signal:AbortSignal,progress:(n:number)=>void) {
  return new Promise<string>((resolve,reject)=>{
    signal.throwIfAborted()
    const xhr=new XMLHttpRequest()
    const stop=()=>xhr.abort()
    xhr.open('POST',url)
    for(const [k,v] of Object.entries({...headers(owner),...extra}))xhr.setRequestHeader(k,v)
    xhr.upload.onprogress=e=>progress(e.loaded)
    xhr.onload=()=>{
      if(xhr.status===200){resolve(xhr.responseText);return}
      let detail=''
      try{detail=JSON.parse(xhr.responseText).error}catch{}
      reject(new UploadError(xhr.status,detail))
    }
    xhr.onabort=xhr.onerror=xhr.ontimeout=()=>reject(signal.reason||new UploadError(0))
    xhr.onloadend=()=>signal.removeEventListener('abort',stop)
    if(body instanceof ArrayBuffer)xhr.timeout=180000
    signal.addEventListener('abort',stop,{once:true})
    xhr.send(body)
  })
}
export async function write(owner:string,id:string,offset:number,part:string,buffer:ArrayBuffer,
                            signal:AbortSignal,progress:(n:number)=>void):Promise<Session> {
  const text=await send(owner,root+'write',buffer,{
    'Content-Type':'application/octet-stream','Upload-Id':id,'Upload-Offset':String(offset),
    'Upload-Part-Length':String(buffer.byteLength),'Upload-Part-SHA256':part
  },signal,progress)
  try{return JSON.parse(text)}catch{throw new UploadError(0)}
}
