import {ref,shallowRef} from 'vue'
import {auth} from '../toolApi'
import {explain,FileError} from './fileApi'

const endpoint='/service/file/batchDownload/'
interface Batch {
  batchId:string
  path:string
  expiresAtMs:number
  fileCount:number
  directoryCount:number
  totalBytes:string
}

const invalid=()=>new Error('无法识别批量下载清单')
const id=(key:unknown)=>typeof key==='string'&&/^[a-f0-9]{32}$/.test(key)

function info(data:Batch):Batch{
  if(!id(data?.batchId)||typeof data.path!=='string'||!Number.isSafeInteger(data.expiresAtMs)||
    ![data.fileCount,data.directoryCount].every(n=>Number.isSafeInteger(n)&&n>=0)||
    data.fileCount+data.directoryCount>10000||typeof data.totalBytes!=='string'||!/^\d+$/.test(data.totalBytes))
    throw invalid()
  const {batchId,path,expiresAtMs,fileCount,directoryCount,totalBytes}=data
  return {batchId,path,expiresAtMs,fileCount,directoryCount,totalBytes}
}

function documentFor(batch:Batch,items:{name:string;key:string}[]){
  if(!Array.isArray(items)||items.length!==batch.fileCount+1)throw invalid()
  const keys=new Set<string>()
  const lines=items.map((item,index)=>{
    if(!id(item?.key)||keys.has(item.key)||typeof item.name!=='string')throw invalid()
    keys.add(item.key)
    if(index===batch.fileCount){
      if(item.name!=='move_path.ps1')throw invalid()
    }else if(!/^[1-9]\d*(\.[a-zA-Z0-9_-]{1,32})?$/.test(item.name)||
      item.name.split('.')[0]!==String(index+1))throw invalid()
    return location.origin+endpoint+'item/'+item.name+'?key='+item.key+'\r\n'
  })
  return new Blob(lines,{type:'text/plain;charset=utf-8'})
}

async function request(action:string,body:object,signal:AbortSignal){
  const result=await fetch(endpoint+action,{method:'POST',body:JSON.stringify(body),signal,
    headers:{...auth(),'Content-Type':'application/json'},cache:'no-store',redirect:'error'})
  if(!result.ok){
    const errors:Record<number,string>={400:'请选择有效的目录',403:'目录包含不可访问的项目或链接',
      404:'目录或任务已不存在，请刷新',412:'目录包含不支持的文件',413:'清单超出上限，请分目录生成',
      429:'任务数量或内存达到上限，请先撤销不用的链接',503:'服务器繁忙，请稍后重试'}
    throw new FileError(result.status,errors[result.status]||'批量下载链接操作失败（HTTP '+result.status+'）')
  }
  return result.json()
}

export function useBatchDownloads(lifetime:AbortSignal){
  const entries=shallowRef<Batch[]>([]),busy=ref(''),message=ref(''),error=ref('')
  const latest=ref(''),visible=ref(false)
  let generation=0,documentBlob:Blob|undefined
  function clear(){
    latest.value=''
    documentBlob=undefined
  }
  lifetime.addEventListener('abort',clear,{once:true})
  function cancel(){
    if(busy.value!=='create')return
    ++generation
    busy.value=''
    message.value='已取消准备'
  }
  function save(){
    if(!documentBlob)return
    const url=URL.createObjectURL(documentBlob)
    const link=document.createElement('a')
    link.download='batch_download_link.txt'
    link.href=url
    try{link.click()}finally{setTimeout(()=>URL.revokeObjectURL(url),1000)}
  }
  async function run(action:'create'|'list'|'revoke',value=''){
    if(busy.value||lifetime.aborted)return
    visible.value=true
    busy.value=action
    const current=++generation
    error.value=message.value=''
    try{
      if(action==='create'){
        // A cancelled fetch can still publish grants. Collect the id and revoke a late result.
        const data=await request(action,{path:value},lifetime)
        if(current!==generation){
          if(id(data?.batchId))await request('revoke',{batchId:data.batchId},lifetime)
          return
        }
        const batch=info(data)
        documentBlob=documentFor(batch,data.items)
        entries.value=[batch,...entries.value]
        latest.value=batch.batchId
        message.value='链接已生成，请在下载管理器中查看文本文件。'
        save()
      }else if(action==='list'){
        const data=await request(action,{},lifetime)
        if(!Array.isArray(data?.batches))throw invalid()
        entries.value=data.batches.map(info)
        if(!entries.value.some(b=>b.batchId===latest.value))clear()
      }else{
        await request(action,{batchId:value},lifetime)
        entries.value=entries.value.filter(b=>b.batchId!==value)
        if(latest.value===value)clear()
        message.value='链接已撤销，已开始的传输可以继续完成。'
      }
    }catch(e){
      if(!lifetime.aborted&&current===generation)error.value=explain(e)
    }finally{
      if(current===generation)busy.value=''
    }
  }
  return {entries,busy,message,error,latest,visible,run,cancel,save}
}
