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

export function archiveDownload(paths:string[],singleDirectory:boolean,options:Options,supported:boolean,basePath?:string):BrowserDownload{
  if(basePath!==undefined)return {kind:'archive',body:JSON.stringify({tree:{basePath,paths},...options})}
  return {kind:'archive',body:supported?JSON.stringify({paths,...options}):'',
    legacy:supported?undefined:()=>legacyDownload(paths,singleDirectory,options)}
}
