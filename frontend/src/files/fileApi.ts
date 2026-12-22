import {auth,parseCapabilities} from '../toolApi'

export class FileError extends Error {
  constructor(readonly status:number,message:string){
    super(message)
  }
}

export function explain(e:unknown){
  if(e instanceof FileError&&e.status===401){
    location.assign('/user/login?next=/user/files')
    return '登录已失效，请重新登录'
  }
  if(e instanceof TypeError)return '无法连接服务器，请检查网络连接'
  if(e instanceof SyntaxError)return '无法识别服务器的响应'
  if(e instanceof DOMException&&e.name==='TimeoutError')return '请求超时，请重试'
  return e instanceof Error?e.message:'文件查询失败'
}

// A failed probe must not silently switch a resumable upload to ordinary upload.
export async function discoverFiles(signal:AbortSignal){
  const response=await fetch('/service/capabilities',{headers:auth(),cache:'no-store',
    redirect:'error',signal:AbortSignal.any([signal,AbortSignal.timeout(15000)])})
  if(response.status===404)return
  if(!response.ok)throw new FileError(response.status,'查询服务器能力失败（HTTP '+response.status+'）')
  const caps=parseCapabilities(await response.json())
  if(!caps||[caps.listFiles,caps.getFileInfo,caps.browserArchiveDownload,caps.browserFileDownload,caps.browserFilePreview,caps.batchDownloadLinks]
    .some(v=>v!==undefined&&typeof v!=='boolean'))
    throw new Error('无法识别服务器的文件查询能力')
  return caps
}

export async function query(op:'list'|'listFiles'|'info'|'search',path:string,signal:AbortSignal,options?:object){
  const response=await fetch('/service/file/'+op,{method:'POST',signal,cache:'no-store',
    headers:{...auth(),'Content-Type':'application/json'},body:JSON.stringify({...options,path}),redirect:'error'})
  if(!response.ok){
    const errors:Record<number,string>={
      400:op==='search'?'请检查搜索目录和关键词':'请输入有效的绝对路径',403:op==='info'?'没有权限读取属性':'没有权限读取此目录',
      404:op==='info'?'文件或目录已不存在，请刷新目录':'找不到此目录',
      412:'不支持此文件类型',413:'文件记录过大',503:'服务器繁忙，请稍后重试'
    }
    const action=op==='search'?'搜索文件':op==='info'?'读取属性':'读取文件列表'
    throw new FileError(response.status,errors[response.status]||action+'失败（HTTP '+response.status+'）')
  }
  return response
}
