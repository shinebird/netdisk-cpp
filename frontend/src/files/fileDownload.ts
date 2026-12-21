import {auth,encode} from '../toolApi'
import {legacyAttachment,type BrowserDownload} from './browserDownload'

function legacyFile(path:string,links=false){
  const login=auth()
  const route=links?'batchDownload':'download'
  legacyAttachment('/service/file/'+route+'?'+new URLSearchParams({
    username:login.username,token:login.Token,path:encode(path.replaceAll('\\','/')),
    ...(links?{domain:encode(location.hostname)}:{})
  }))
}

export function fileDownload(path:string,supported:boolean):BrowserDownload{
  return {kind:'file',body:JSON.stringify({path}),legacy:supported?undefined:()=>legacyFile(path)}
}

export function batchLinks(path:string):BrowserDownload{
  return {kind:'file',body:'',legacy:()=>legacyFile(path,true)}
}
