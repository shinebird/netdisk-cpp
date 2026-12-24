import {matches,storedLogin} from './session'

const pageLogin=storedLogin()
export function auth(){
  if(!matches(pageLogin))throw new Error('登录已切换，请刷新页面。')
  return {...pageLogin}
}
export const encode = (value:string) => btoa(encodeURIComponent(value))
export function bytes(value:number) {
  const units=['B','KiB','MiB','GiB','TiB','PiB']
  const n=Math.min(units.length-1,Math.max(0,Math.floor(Math.log2(value || 1)/10)))
  return (value / 1024**n).toLocaleString('zh-CN',{maximumFractionDigits:2})+' '+units[n]
}
export async function post(path:string, body:unknown, headers:Record<string,string>=auth()) {
  const response=await fetch(path,{method:'POST',headers:{...headers,'Content-Type':'application/json'},body:JSON.stringify(body),redirect:'error'})
  if (!response.ok) throw new Error('HTTP '+response.status)
  return response.json()
}
export interface Profile {method:string; codec?:string; minLevel:number; maxLevel:number; defaultLevel:number}
export const legacy:Profile[]=['zip','xz','zstd','tar','gzip','bzip2'].map(method=>({
  method,minLevel:0,maxLevel:method==='tar'?0:method==='zstd'?22:9,defaultLevel:method==='tar'?0:method==='zstd'?4:9
}))
export interface ResumableUpload {
  checkpointBytes:number
  maxChunkBytes:number
  sessionTtlSeconds:number
  receiptTtlSeconds:number
  persistent:boolean
  crossProtocol:boolean
}
export interface Capabilities {
  archiveLinks?:{version:number;createArchive:boolean;extractArchive:boolean;copyFallback:boolean;symbolicLinks:boolean;hardLinks:boolean;methods:string[]}
  backgroundArchiveLinks?:Capabilities['archiveLinks']
  archiveTree?:{version:number;maxSelections:number;maxRequestBytes:number}
  backgroundArchiveTree?:Capabilities['archiveTree']
  deltaPreflight?:{version:number;archivePeer:boolean;archiveUpload:boolean;archiveDownload:boolean;fileUpload:boolean;fileDownload:boolean}
  archiveResume?:{version:number;methods:string[];upload:boolean;download:boolean;peer:boolean;persistent:boolean;retentionSeconds:number}
  archiveDelta?:{version:number;incrementalVersion:number;weakAlgorithm:string;strongAlgorithm:string;upload:boolean;download:boolean;backgroundPush:boolean;backgroundPull:boolean}
  archiveIncremental?:{version:number;algorithm:string;methods:string[];upload:boolean;download:boolean;backgroundPush:boolean;backgroundPull:boolean}
  archiveConflicts?:{version:number;skipExisting:boolean;skipIdentical?:boolean;overwriteIfDifferent?:boolean;skipWithLinks:boolean;backgroundPush:boolean;backgroundPull:boolean}
  integrityVerification?:{version:number;algorithm:string;file:boolean;directory:boolean;links:boolean;peer:boolean;progressWebSocket:boolean;maxEntries:number;maxIssues:number}
  archivePreflight?:{version:number;contentVersion?:number;contentPeer?:boolean;contentAlgorithm?:string;source:boolean;destination:boolean;peer:boolean;sessionVersion?:number;cancellation?:boolean;progressWebSocket?:boolean}
  fileLinks?:{version:number;inspect:boolean;compare:boolean}
  fileSearch?:{version:number;maxResults:number;maxDepth:number;maxScanned:number}
  transferTasks?:boolean
  transferLimits?:{version:number;taskRate:boolean;dynamicTaskRate:boolean}
  taskNaming?:{version:number;maxCodePoints:number;maxBytes:number;rename:boolean}
  taskManagement?:{version:number;maxItems:number;batchStop:boolean;historyVisibility:boolean}
  taskListWebSocket?:{version:number;sampleIntervalMs:number}
  taskHistory?:{persistent:boolean;retentionSeconds:number;maxPerUser:number;maxTotal:number}
  backgroundBatchUpload?:boolean
  backgroundGrpcUpload?:boolean
  backgroundVerifiedHttpsUpload?:boolean
  uploadArchive?:boolean
  archiveReceipts?:{retentionSeconds:number;persistent:boolean;crossProtocol:boolean}
  backgroundExtraction?:boolean
  backgroundArchivePull?:boolean
  backgroundGrpcPull?:boolean
  downloadArchive?:boolean
  serverStatus?:boolean
  sessionLogout?:boolean
  logoutAllSessions?:boolean
  listFiles?:boolean
  getFileInfo?:boolean
  browserArchiveDownload?:boolean
  browserFileDownload?:boolean
  browserFilePreview?:boolean
  batchDownloadLinks?:boolean
  resumableUpload?:ResumableUpload
  socks5Proxy?:boolean
  outboundVersion?:number
  websocketAuth?:boolean
  download:Profile[]
  batchDownloadArchive:boolean
  batchUploadArchive:boolean
}
export function linkMethods(c:Capabilities['archiveLinks'],restore=false){
  return c?.version===1&&(restore?c.extractArchive:c.createArchive)===true&&c.symbolicLinks===true&&
    c.hardLinks===true&&Array.isArray(c.methods)?c.methods:[]
}
export function linkProfiles(profiles:Profile[],methods:string[]){
  return profiles.filter(p=>methods.includes(p.method)).sort((a,b)=>Number(b.method==='zstd')-Number(a.method==='zstd'))
}
export function parseCapabilities(data:any):Capabilities|undefined {
    if (data?.version===1 && Array.isArray(data.download) && data.download.length &&
      data.download.every((p:Profile)=>typeof p?.method==='string' && typeof p.codec==='string' &&
        [p.minLevel,p.maxLevel,p.defaultLevel].every(Number.isSafeInteger) &&
        p.minLevel<=p.defaultLevel && p.defaultLevel<=p.maxLevel && p.maxLevel-p.minLevel<=128))
      return data
}
export async function capabilities(origin='',headers=auth()) {
  try {
    const response=await fetch(origin+'/service/capabilities',{headers,cache:'no-store',redirect:'error'})
    if (!response.ok) return
    const data=await response.json()
    return parseCapabilities(data)
  } catch { /* Legacy servers may return an HTML page. */ }
}
export function saved<T>(key:string,fallback:T):T {
  try { return JSON.parse(localStorage.getItem(key) || 'null') ?? fallback } catch { return fallback }
}
