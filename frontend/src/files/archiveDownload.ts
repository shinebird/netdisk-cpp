import {archiveSelection} from '../transfer/archiveSelection'
import {auth,encode} from '../toolApi'
import {legacyAttachment,type BrowserDownload} from './browserDownload'

interface Options {method:string;codec?:string;level:number}

function legacyDownload(paths:string[],singleDirectory:boolean,options:Options){
  const {method,level,codec}=options
  const names=paths.map(p=>p.replaceAll('\\','/'))
  const route=singleDirectory?'/service/file/download':'/service/file/batchDownload/zip'
  const login=auth()
  const url=route+'?'+new URLSearchParams({username:login.username,token:login.Token,
    path:encode(singleDirectory?names[0]:JSON.stringify(names)),compressMethod:method,
    level:String(level),...(codec?{codec}:{}),...(singleDirectory?{useZip:'true'}:{})})
  legacyAttachment(url)
}

export function archiveDownload(paths:string[],singleDirectory:boolean,options:Options,supported:boolean,basePath?:string,preserveLinks=false):BrowserDownload{
  if(supported||basePath!==undefined||preserveLinks)
    return {kind:'archive',body:JSON.stringify({...archiveSelection(paths,basePath),...options,...(preserveLinks?{preserveLinks:true}:{})})}
  return {kind:'archive',body:'',
    legacy:()=>legacyDownload(paths,singleDirectory,options)}
}
