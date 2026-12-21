import {ref} from 'vue'
import {auth,encode} from '../toolApi'
import {explain,FileError} from './fileApi'

interface Options {method:string;codec?:string;level:number}
const endpoint='/service/file/download/archive/'
const split='所选路径过长，请分批下载'

function legacyDownload(paths:string[],singleDirectory:boolean,options:Options){
  const {method,level,codec}=options
  const names=paths.map(p=>p.replaceAll('\\','/'))
  const route=singleDirectory?'/service/file/download':'/service/file/batchDownload/zip'
  const login=auth()
  const url=route+'?'+new URLSearchParams({username:login.username,token:login.Token,
    path:encode(singleDirectory?names[0]:JSON.stringify(names)),compressMethod:method,
    level:String(level),...(codec?{codec}:{}),...(singleDirectory?{useZip:'true'}:{})})
  if(url.length>7000)throw new Error('旧版服务器的下载地址过长，请分批下载')
  const link=document.createElement('a')
  link.href=url
  link.download=''
  link.click()
}

// A successful attachment goes straight to the browser. Only errors navigate the frame.
// Give each submission its own target so a second download cannot interrupt the first.
function submit(id:string,failed:(message:string)=>void){
  const frame=document.createElement('iframe')
  frame.name='archive-'+id
  frame.hidden=true
  frame.onload=()=>{
    const doc=frame.contentDocument
    if(doc?.URL==='about:blank')return
    const message=doc?.body?.textContent?.trim()
    frame.remove()
    if(message==='Login expired')failed('登录已失效，请重新登录')
    else if(message==='Cannot prepare archive')failed('所选项目已不可用，请刷新目录后重试')
    else failed('未能开始下载，请重新准备压缩包')
  }
  const form=document.createElement('form')
  form.method='post'
  form.target=frame.name
  form.action=endpoint+'save?id='+id
  document.body.append(frame,form)
  try{form.submit()}finally{form.remove()}
}

export function useArchiveDownload(lifetime:AbortSignal){
  const supported=ref(false),preparing=ref(false),status=ref(''),failure=ref('')
  let current:AbortController|undefined
  function reset(){
    current?.abort()
    current=undefined
    preparing.value=false
    status.value=failure.value=''
  }
  function cancelPreparation(){
    reset()
    status.value='已取消准备'
  }
  async function download(paths:string[],singleDirectory:boolean,options:Options){
    if(preparing.value||lifetime.aborted||!paths.length)return
    reset()
    const request=current=new AbortController()
    const signal=AbortSignal.any([lifetime,request.signal])
    preparing.value=true
    try{
      if(!supported.value){
        legacyDownload(paths,singleDirectory,options)
      }else{
        const body=JSON.stringify({paths,...options})
        if(new TextEncoder().encode(body).length>1024*1024)throw new Error(split)
        const response=await fetch(endpoint+'prepare',{method:'POST',body,signal,
          headers:{...auth(),'Content-Type':'application/json'},credentials:'same-origin',
          cache:'no-store',redirect:'error'})
        if(!response.ok){
          const errors:Record<number,string>={
            400:'请检查所选路径和压缩设置',403:'没有权限下载所选项目',
            404:'所选项目已不存在，请刷新目录',409:'所选项目包含同名项，请分批下载',
            413:split,429:'等待下载的压缩包过多，请稍后重试',503:'服务器繁忙，请稍后重试'
          }
          throw new FileError(response.status,errors[response.status]||'准备压缩包失败（HTTP '+response.status+'）')
        }
        const ticket=await response.json()
        signal.throwIfAborted()
        if(typeof ticket?.downloadId!=='string'||!/^[a-f0-9]{32}$/.test(ticket.downloadId)||
          !Number.isSafeInteger(ticket.expiresIn)||ticket.expiresIn<1)
          throw new Error('无法识别服务器的下载凭据')
        submit(ticket.downloadId,message=>{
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
      if(current===request)preparing.value=false
    }
  }
  return {supported,preparing,status,failure,download,cancelPreparation,reset}
}
