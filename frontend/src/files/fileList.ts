import {query} from './fileApi'

export type LinkKind='REGULAR'|'DIRECTORY'|'SYMBOLIC_LINK'|'REPARSE_POINT'|'OTHER'
export interface Entry {
  linkInfo?:{kind:LinkKind;hardLinkCount?:bigint;target?:string}
  fileName:string
  absolutePath:string
  isDirectory:boolean
  fileSize:bigint|null
  lastModified:bigint
  isRegularFile?:boolean
}

function invalid():never {
  throw new Error('服务器返回了无效的文件记录')
}

function record(value:unknown){
  if(!value||typeof value!=='object'||Array.isArray(value))invalid()
  return value as Record<string,unknown>
}

function identity(row:Record<string,unknown>){
  const {fileName,absolutePath,isDirectory}=row
  if(typeof fileName!=='string'||fileName.includes('\0')||typeof isDirectory!=='boolean'||
    typeof absolutePath!=='string'||!absolutePath||absolutePath.includes('\0'))invalid()
  return {fileName,absolutePath,isDirectory}
}

function integer(value:unknown,signed=false){
  if(typeof value!=='string'||value.length>20||!/^(0|-?[1-9]\d*)$/.test(value))invalid()
  const n=BigInt(value)
  if((signed?BigInt.asIntN(64,n):BigInt.asUintN(64,n))!==n)invalid()
  return n
}

export function entry(value:unknown,inspect=false,detail=false):Entry {
  const row=record(value)
  const result:Entry={...identity(row),fileSize:row.fileSize===null?null:integer(row.fileSize),
    lastModified:integer(row.lastModifiedMs,true)}
  if(!inspect)return result
  const {kind,hardLinkCount,target}=record(row.linkInfo)
  if(kind!=='REGULAR'&&kind!=='DIRECTORY'&&kind!=='SYMBOLIC_LINK'&&kind!=='REPARSE_POINT'&&kind!=='OTHER')invalid()
  if(result.isDirectory!==(kind==='DIRECTORY')||(detail&&row.isRegularFile!==(kind==='REGULAR')))invalid()
  result.linkInfo={kind}
  if(hardLinkCount!==undefined){
    const n=integer(hardLinkCount)
    if(kind!=='REGULAR'||n===0n)invalid()
    result.linkInfo.hardLinkCount=n
  }
  if(target!==undefined){
    if(!detail||kind!=='SYMBOLIC_LINK'||typeof target!=='string'||!target||
      target.startsWith('/')||/[\\:\x00-\x1f\x7f]/.test(target)||new TextEncoder().encode(target).length>4096)invalid()
    result.linkInfo.target=target
  }
  return result
}

function legacyEntry(value:unknown):Entry {
  const row=record(value)
  const {fileSize,fileSizeAvailable,lastModified}=row
  const time=typeof lastModified==='string'?Date.parse(lastModified):lastModified
  if(typeof time!=='number'||!Number.isSafeInteger(time)||typeof fileSize!=='number'||
    !Number.isInteger(fileSize)||fileSize<0||
    (fileSizeAvailable!==undefined&&typeof fileSizeAvailable!=='boolean'))invalid()
  return {...identity(row),lastModified:BigInt(time),
    fileSize:fileSizeAvailable===false||!Number.isSafeInteger(fileSize)?null:BigInt(fileSize)}
}

export async function getFileInfo(path:string,signal:AbortSignal,inspect=false,sameFileAs?:string){
  const response=await query('info',path,AbortSignal.any([signal,AbortSignal.timeout(60000)]),
    inspect?{inspectLinks:true,sameFileAs}:undefined)
  const row=record(await response.json())
  const info=entry(row,inspect,true)
  if(sameFileAs!==undefined&&(typeof row.sameFile!=='boolean'||row.isRegularFile!==true))invalid()
  if(typeof row.isRegularFile!=='boolean'||(row.isRegularFile&&info.isDirectory)||
    info.absolutePath!==path)invalid()
  return {...info,isRegularFile:row.isRegularFile,sameFile:row.sameFile}
}

// A transport chunk can contain many lines, or just part of one UTF-8 character.
const limit=256*1024
type Progress=(entries:readonly Entry[])=>void
export async function readEntries(body:ReadableStream<Uint8Array>,signal:AbortSignal,progress:Progress,
  decode:(row:Record<string,unknown>,count:number)=>Entry|'end'|undefined){
  const reader=body.getReader()
  const decoder=new TextDecoder('utf-8',{fatal:true,ignoreBOM:true})
  const pending=new Uint8Array(limit)
  const entries:Entry[]=[]
  const paths=new Set<string>()
  let used=0,ended=false,lastYield=performance.now()
  function line(bytes:Uint8Array){
    if(ended)invalid()
    let value:unknown
    try{value=JSON.parse(decoder.decode(bytes))}catch{invalid()}
    const row=record(value)
    const file=decode(row,entries.length)
    if(file==='end'){ended=true;return}
    if(!file)return
    if(paths.has(file.absolutePath))invalid()
    paths.add(file.absolutePath)
    entries.push(file)
  }

  try{
    for(;;){
      signal.throwIfAborted()
      const {value,done}=await reader.read()
      if(done)break
      const before=entries.length
      let start=0
      while(start<value.length){
        const lf=value.indexOf(10,start)
        const part=value.subarray(start,lf<0?value.length:lf)
        if(used+part.length>=limit)throw new Error('文件记录过大')
        if(used||lf<0){
          pending.set(part,used)
          used+=part.length
          if(lf<0)break
          line(pending.subarray(0,used))
          used=0
        }else line(part)
        start=lf+1
      }
      if(entries.length!==before){
        progress(entries)
        // Yield even if the next read can be satisfied entirely from buffered data.
        if(!ended&&(!before||performance.now()-lastYield>=32)){
          await new Promise(resolve=>setTimeout(resolve,0))
          lastYield=performance.now()
        }
      }
    }
    if(used||!ended)throw new Error('文件列表接收不完整')
    return entries
  }catch(e){
    await reader.cancel().catch(()=>{})
    throw e
  }finally{reader.releaseLock()}
}

export async function listFiles(path:string,stream:boolean,signal:AbortSignal,progress:Progress,inspect=false){
  if(inspect&&!stream)invalid()
  const response=await query(stream?'list':'listFiles',path,signal,inspect?{inspectLinks:true}:undefined)
  if(!stream){
    const rows=await response.json()
    if(!Array.isArray(rows))invalid()
    return rows.map(legacyEntry)
  }
  return readList(ndjson(response),signal,progress,inspect)
}

export function readList(body:ReadableStream<Uint8Array>,signal:AbortSignal,progress:Progress,inspect=false){
  return readEntries(body,signal,progress,(row,count)=>{
    if('end' in row){
      if(row.end!==true||Object.keys(row).length!==2||row.count!==String(count))
        throw new Error('目录列表结束记录或项目数不正确')
      return 'end'
    }
    return entry(row,inspect)
  })
}

export function ndjson(response:Response){
  if(!response.body||response.headers.get('Content-Type')?.split(';')[0].trim().toLowerCase()!=='application/x-ndjson'){
    void response.body?.cancel().catch(()=>{})
    invalid()
  }
  return response.body
}
