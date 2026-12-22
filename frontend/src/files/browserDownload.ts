import {ref} from 'vue'
import {auth} from '../toolApi'
import {explain,FileError} from './fileApi'

export interface BrowserDownload {
  kind:'archive'|'file'
  body:string
  legacy?:()=>void
}

const base='/service/file/download/'

export function legacyAttachment(url:string){
  if(url.length>7000)throw new Error('旧版服务器的下载地址过长，请分批下载')
  const link=document.createElement('a')
  link.href=url
  link.download=''
  link.click()
}

async function prepare({kind,body}:BrowserDownload,signal:AbortSignal){
  const archive=kind==='archive'
  const tooLong=archive?'所选路径过长，请分批下载':'文件路径过长'
  if(new TextEncoder().encode(body).length>(archive?1024:256)*1024)throw new Error(tooLong)
  const response=await fetch(base+(archive?'archive/prepare':'prepare'),{method:'POST',body,signal,
    headers:{...auth(),'Content-Type':'application/json'},credentials:'same-origin',
    cache:'no-store',redirect:'error'})
  if(!response.ok){
    const errors:Record<number,string>={
      400:'请检查所选路径和下载设置',403:'没有权限下载所选项目',
      404:'所选项目已不存在，请刷新目录',409:'归档路径冲突，请检查同名项和重复选择的子项',
      413:tooLong,429:'等待下载的项目过多，请稍后重试',503:'服务器繁忙，请稍后重试'
    }
    throw new FileError(response.status,errors[response.status]||'准备下载失败（HTTP '+response.status+'）')
  }
  const ticket=await response.json()
  signal.throwIfAborted()
  if(typeof ticket?.downloadId!=='string'||!/^[a-f0-9]{32}$/.test(ticket.downloadId)||
    !Number.isSafeInteger(ticket.expiresIn)||ticket.expiresIn<1||
    (!archive&&(typeof ticket.directory!=='boolean'||ticket.rangeSupported!==true)))
    throw new Error('无法识别服务器的下载凭据')
  return ticket.downloadId as string
}

// An attachment is handed to the browser. Only errors navigate the frame.
// Each download gets its own target, so starting another cannot interrupt it.
function submit(kind:BrowserDownload['kind'],id:string,failed:(message:string)=>void){
  const frame=document.createElement('iframe')
  frame.name=kind+'-'+id
  frame.hidden=true
  frame.onload=()=>{
    const doc=frame.contentDocument
    if(doc?.URL==='about:blank')return
    const message=doc?.body?.textContent?.trim()
    frame.remove()
    if(message==='Login expired')failed('登录已失效，请重新登录')
    else if(message==='Cannot prepare archive'||message==='Unable to access download path')
      failed('所选项目已不可用，请刷新目录后重试')
    else if(message==='File version mismatch')failed('文件已变化，请刷新目录后重新下载')
    else failed('未能开始下载，请重新准备')
  }
  if(kind==='file'){
    frame.src=base+'save/'+id
    document.body.append(frame)
    return
  }
  const form=document.createElement('form')
  form.method='post'
  form.target=frame.name
  form.action=base+'archive/save?id='+id
  document.body.append(frame,form)
  try{form.submit()}finally{form.remove()}
}

export function useBrowserDownload(lifetime:AbortSignal){
  const preparing=ref<BrowserDownload['kind']>(),status=ref(''),failure=ref('')
  let current:AbortController|undefined
  function reset(){
    current?.abort()
    current=undefined
    preparing.value=undefined
    status.value=failure.value=''
  }
  function cancelPreparation(){
    reset()
    status.value='已取消准备'
  }
  async function download(task:BrowserDownload){
    if(preparing.value||lifetime.aborted)return
    reset()
    const request=current=new AbortController()
    const signal=AbortSignal.any([lifetime,request.signal])
    preparing.value=task.kind
    try{
      if(task.legacy)task.legacy()
      else{
        const id=await prepare(task,signal)
        signal.throwIfAborted()
        submit(task.kind,id,message=>{
          if(!signal.aborted){
            status.value=''
            failure.value=message
          }
        })
      }
      status.value='已发起下载，请在浏览器下载管理器中查看进度'
    }catch(e){
      if(!signal.aborted)failure.value=explain(e)
    }finally{
      if(current===request)preparing.value=undefined
    }
  }
  return {preparing,status,failure,download,cancelPreparation,reset}
}
