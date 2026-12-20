import {bytes} from '../toolApi'
import {control,UploadError,validate,write,type Receipt,type Session} from './uploadApi'
import {remove,save,type RecordData} from './uploadStore'
import type {HashClient} from './hashClient'

export type Result='done'|'skipped'|'canceled'
export interface Task {
  data:RecordData
  file?:File
  state:Result|'queued'|'running'|'paused'|'error'|'expired'
  phase:string
  sent:number
  rate:number
  cancel:boolean
}

export const randomId=()=>Array.from(crypto.getRandomValues(new Uint8Array(16)),
  n=>n.toString(16).padStart(2,'0')).join('')

function wait(ms:number,signal:AbortSignal){
  return new Promise<void>((resolve,reject)=>{
    signal.throwIfAborted()
    const abort=()=>{clearTimeout(timer);reject(signal.reason)}
    const timer=setTimeout(()=>{signal.removeEventListener('abort',abort);resolve()},ms)
    signal.addEventListener('abort',abort,{once:true})
  })
}

export function checkSession(record:RecordData,s:Session) {
  validate(s)
  if((record.uploadId && record.uploadId!==s.uploadId)||record.fileName!==s.fileName||
    record.directory!==s.directory||record.size!==Number(s.fileSize))
    throw new Error('服务器记录与本地上传任务不匹配')
  if(Number(s.committedOffset)<record.offset||
     (record.offset===Number(s.committedOffset)&&record.prefix&&record.prefix!==s.prefixSha256))
    throw new Error('服务器检查点发生变化，请核对文件')
}

export function checkReceipt(record:RecordData,r?:Receipt) {
  if(!r||r.uploadId!==record.uploadId||r.bytesWritten!==String(record.size)||
    !record.sha256||r.sha256!==record.sha256||!Number.isSafeInteger(r.committedAtMs))
    throw new Error('无法核实上传回执，请核对目标文件')
  return 'done' as const
}

async function begin(task:Task,signal:AbortSignal) {
  const d=task.data
  const fresh=!d.requestId
  if(fresh)d.requestId=randomId()
  try{await save(d)}
  catch{
    if(fresh)d.requestId=''
    throw new Error('无法保存上传记录，请检查浏览器存储权限和剩余空间')
  }
  for(;;){
    try{
      return await control(d.owner,'begin',{requestId:d.requestId,directory:d.directory,
        fileName:d.fileName,fileSize:String(d.size),confirmed:d.confirmed,digestMode:'STREAMING'},signal)
    }catch(e){
      if(e instanceof UploadError&&[400,429].includes(e.status)){
        // The server explicitly declined the begin. Do not retry it just to cancel.
        d.requestId=''
        await remove(d)
        if(task.cancel)return
      }
      if(!(e instanceof UploadError&&e.status===409&&e.detail==='File already exists'&&!d.confirmed))throw e
      if(task.cancel||!confirm(d.fileName+' 已存在，是否覆盖？'))return
      // Confirmation changes immutable begin metadata and therefore needs a new id.
      d.confirmed=true
      d.requestId=randomId()
      await save(d)
    }
  }
}

export async function transfer(task:Task,step:number,signal:AbortSignal,getHash:()=>HashClient):Promise<Result>{
  const d=task.data
  const status=()=>control(d.owner,'status',{uploadId:d.uploadId},signal)
  let session:Session|undefined
  let retries=0, busy=0
  const start=performance.now()
  let base=-1
  for(;;){
    signal.throwIfAborted()
    try{
      if(!session){
        task.phase=task.cancel?'正在取消':d.uploadId?'正在查询进度':'正在创建任务'
        if(task.cancel&&!d.uploadId&&!d.requestId)return 'canceled'
        session=d.uploadId?await status():await begin(task,signal)
        if(!session)return task.cancel?'canceled':'skipped'
      }
      const s:Session=session
      checkSession(d,s)
      if(!d.uploadId){
        d.uploadId=s.uploadId
        await save(d)
      }
      if(s.state==='ABORTED')return 'canceled'
      if(s.state==='EXPIRED')throw new UploadError(410)
      if(s.state==='IN_DOUBT')throw new Error('发布结果待核实，请先核对目标文件，勿重复上传')
      if(s.state==='COMMITTED')return checkReceipt(d,s.receipt)
      if(s.state==='VERIFYING'||s.state==='WRITING'||s.state==='PUBLISHING'){
        task.phase=s.state==='VERIFYING'?'服务器已复核 '+bytes(Number(s.verifiedBytes)):
          s.state==='WRITING'?'等待服务器结束写入':'等待发布结果'
        if(++busy>60)throw new Error('服务器仍在处理，请稍后再查询')
        await wait(Math.min(2000,250*busy),signal)
        session=undefined
        continue
      }
      busy=0
      if(s.state!=='OPEN'&&s.state!=='READY')throw new Error('未知的上传状态')
      if(task.cancel){
        const result=await control(d.owner,'abort',{uploadId:d.uploadId},signal)
        if(result.uploadId!==d.uploadId||result.state!=='ABORTED')throw new Error('服务器未确认取消')
        return 'canceled'
      }
      const offset=Number(s.committedOffset)
      if((s.state==='READY')!==(offset===d.size))throw new Error('服务器进度与状态不一致')
      task.sent=offset
      if(base<0)base=offset
      if(!d.sha256){
        if(!task.file)throw new Error('请重新选择原文件')
        task.phase='校验已上传部分'
        const digest=await getHash().match(task.file,offset,s.prefixSha256,step,signal,
          n=>{task.phase='本地已校验 '+bytes(n)+' / '+bytes(offset)})
        if(s.state==='READY')d.sha256=digest
      }
      if(offset>d.offset)retries=0
      d.offset=offset
      d.prefix=s.prefixSha256
      d.expires=s.expiresAtMs
      await save(d)
      signal.throwIfAborted()
      if(s.state==='READY'){
        if(!d.sha256||d.sha256!==s.prefixSha256)throw new Error('完整文件校验失败')
        task.phase='正在提交并核对回执'
        const receipt=await control(d.owner,'commit',{uploadId:d.uploadId,sha256:d.sha256},signal)
        return checkReceipt(d,receipt)
      }
      if(!task.file||d.sha256)throw new Error('请核对原文件和服务器进度')
      task.phase='正在读取并校验下一段'
      const part=await getHash().prepare(task.file,Math.min(d.size-offset,step),signal)
      task.phase='正在上传'
      session=await write(d.owner,d.uploadId,offset,part.part,part.buffer,signal,n=>{
        task.sent=offset+n
        task.rate=(task.sent-base)*1000/Math.max(1,performance.now()-start)
        if(task.sent===part.end)task.phase='等待服务器确认'
      })
      if(Number(session.committedOffset)!==part.end||session.prefixSha256!==part.prefix)
        throw new Error('服务器返回的分段检查点不一致')
    }catch(e){
      signal.throwIfAborted()
      if(!(e instanceof UploadError&&e.transient)||++retries>3)throw e
      // Lost responses are ambiguous. Repeat begin with the same key, otherwise query first.
      session=undefined
      task.phase='连接中断，准备复查进度（'+retries+'/3）'
      await wait(500*2**(retries-1),signal)
    }
  }
}
