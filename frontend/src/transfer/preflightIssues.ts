export const origins={SOURCE:'源端',DESTINATION:'目标端',TRANSFER:'传输',UNKNOWN:'来源未知'}
export const kinds={REGULAR:'普通文件',DIRECTORY:'目录',SYMBOLIC_LINK:'软链接',REPARSE_POINT:'重解析点',OTHER:'其他类型'}
export const severities={ERROR:'错误',WARNING:'提醒'}
type Kind=keyof typeof kinds
interface Key {origin:keyof typeof origins; severity:keyof typeof severities; code:string}
export interface Issue extends Key {
  entry:string; entryOmitted:boolean; expected?:Kind; actual?:Kind; conflictSegment?:number
}
export interface Group extends Key {count:string;retained:string}
const counters=['files','directories','symbolicLinks','hardLinks','skipped','logicalBytes','payloadBytes',
  'savedBytes','potentialSavedBytes','fallbackBytes','scanned','errors','warnings'] as const
const flags=['potentialKnown','sourceChecked','destinationChecked','capabilitiesChecked','spaceChecked','incomplete','truncated'] as const
export type Report=Record<typeof counters[number],string>&Record<typeof flags[number],boolean>&{
  status:'READY'|'WARNING'|'BLOCKED'|'INCOMPLETE'
  delta?:ReturnType<typeof deltaEstimate>
  storage?:(ReturnType<typeof storageEstimate>&{volumes:ReturnType<typeof storageEstimate>[]})
  contentComparison?:ReturnType<typeof readComparison>
  conflictPolicy?:'skip'|'skip-identical'|'overwrite-if-different'
  comparisonCandidates?:string; comparisonCandidateBytes?:string; estimatedCreatedFiles?:string; estimatedReplacedFiles?:string
  minimumWriteBytes?:string; maximumWriteBytes?:string; writeBytesIfMatched?:string
  estimatedSkippedFiles?:string; estimatedSkippedBytes?:string; estimatedWriteBytes?:string
  availableBytes?:string; issues:Issue[]; issueGroups:Group[]
  issueGroupsComplete:boolean; omittedIssues:string; omittedPaths:string
}

function expect(ok:unknown):asserts ok{if(!ok)throw new Error('Invalid preflight report')}
function object(value:unknown):asserts value is Record<string,unknown>{
  expect(value&&typeof value==='object'&&!Array.isArray(value))
}
function count(value:unknown){
  expect(typeof value==='string'&&/^(0|[1-9]\d{0,19})$/.test(value)&&BigInt(value)<=0xffffffffffffffffn)
  return value
}
function flag(value:unknown){expect(typeof value==='boolean');return value}
function member<T extends object>(table:T,value:unknown):keyof T{
  expect(typeof value==='string'&&Object.hasOwn(table,value))
  return value as keyof T
}
function key(row:Record<string,unknown>,old=false):Key{
  const code=row.code
  expect(typeof code==='string'&&/^[A-Z0-9_]{1,64}$/.test(code))
  return {origin:old?'UNKNOWN':member(origins,row.origin),severity:member(severities,row.severity),code}
}
function issue(row:unknown,old:boolean):Issue{
  object(row)
  const name=row.entry
  expect(typeof name==='string')
  const valid=!name||(!/[\\:\0]/.test(name)&&name.split('/').every(s=>s&&s!=='.'&&s!=='..')&&new TextEncoder().encode(name).length<=256)
  const omitted=old?!valid:flag(row.entryOmitted)
  expect(old||(valid&&(!omitted||!name)))
  const item:Issue={...key(row,old),entry:omitted?'':name,entryOmitted:omitted}
  if(!old){
    if(row.expected!==undefined)item.expected=member(kinds,row.expected)
    if(row.actual!==undefined)item.actual=member(kinds,row.actual)
    const n=row.conflictSegment
    if(n!==undefined){
      expect(name&&typeof n==='number'&&Number.isInteger(n)&&n>=0&&n<name.split('/').length)
      item.conflictSegment=n
    }
  }
  return item
}
const same=(a:Key,b:Key)=>a.origin===b.origin&&a.severity===b.severity&&a.code===b.code
function readComparison(value:unknown,r:Report){
  object(value)
  expect(value.version===1&&value.algorithm==='sha256')
  const bucket=(v:unknown)=>{
    object(v)
    const files=count(v.files),bytes=count(v.bytes)
    expect(files!=='0'||bytes==='0')
    return {files,bytes}
  }
  const created=bucket(value.created),identical=bucket(value.identical)
  const different=bucket(value.different),unresolved=bucket(value.unresolved)
  const sourceRead=count(value.sourceRead),destinationRead=count(value.destinationRead)
  const complete=flag(value.complete)
  const max=BigInt(r.comparisonCandidateBytes!)
  expect(BigInt(sourceRead)<=max&&BigInt(destinationRead)<=max&&BigInt(r.estimatedReplacedFiles!)<=BigInt(different.files))
  expect(r.conflictPolicy!=='skip-identical'||different.files==='0'||r.errors!=='0')
  if(complete)expect(unresolved.files==='0'&&BigInt(sourceRead)===max&&BigInt(destinationRead)===max&&
    r.sourceChecked&&r.destinationChecked&&!r.incomplete)
  else expect(r.errors!=='0'||r.incomplete)
  if(r.sourceChecked&&r.destinationChecked){
    const parts=[created,identical,different,unresolved]
    const sum=(key:'files'|'bytes')=>parts.reduce((n,b)=>n+BigInt(b[key]),0n)
    expect(sum('files')===BigInt(r.files)&&sum('bytes')===BigInt(r.payloadBytes)&&max<=BigInt(r.payloadBytes))
  }
  return {version:1,algorithm:'sha256',complete,created,identical,different,unresolved,sourceRead,destinationRead}
}
// Only these fields can be shown or exported. Do not retain the request or response extensions.
function storageEstimate(raw:unknown){
  object(raw)
  const s={
    plannedWriteBytes:count(raw.plannedWriteBytes),
    largestStagingBytes:count(raw.largestStagingBytes),
    minimumFreeBytes:count(raw.minimumFreeBytes),
    conservativeFreeBytes:count(raw.conservativeFreeBytes),
    replacedBytes:count(raw.replacedBytes),
    availableBytes:raw.availableBytes===undefined?undefined:count(raw.availableBytes)
  }
  expect(BigInt(s.largestStagingBytes)<=BigInt(s.plannedWriteBytes)&&BigInt(s.minimumFreeBytes)<=BigInt(s.conservativeFreeBytes)&&s.plannedWriteBytes===s.conservativeFreeBytes)
  return s
}
function deltaEstimate(raw:unknown){
  object(raw)
  expect(raw.complete===true&&typeof raw.reason==='string')
  object(raw.reasons)
  const reasons=Object.fromEntries(Object.entries(raw.reasons).map(([code,n])=>{
    expect(/^[A-Z_]{1,64}$/.test(code))
    return [code,count(n)]
  }))
  const d={
    complete:true,block:flag(raw.block),reason:raw.reason,reasons,
    logicalBytes:count(raw.logicalBytes),
    reusedFiles:count(raw.reusedFiles),
    reusedFileBytes:count(raw.reusedFileBytes),
    patchedFiles:count(raw.patchedFiles),
    reusedBlocks:count(raw.reusedBlocks),
    reusedBlockBytes:count(raw.reusedBlockBytes),
    literalBytes:count(raw.literalBytes),
    fullTransferFiles:count(raw.fullTransferFiles),
    fullTransferBytes:count(raw.fullTransferBytes),
    fallbackFiles:count(raw.fallbackFiles),
    signatureBytes:count(raw.signatureBytes),
    instructionBytes:count(raw.instructionBytes),
    encodedMetadataBytes:count(raw.encodedMetadataBytes),
    estimatedPayloadBytes:count(raw.estimatedPayloadBytes),
    estimatedSavingBytes:count(raw.estimatedSavingBytes),
    preflightExchangeBytes:count(raw.preflightExchangeBytes),
    sourceReadBytes:count(raw.sourceReadBytes),
    destinationReadBytes:count(raw.destinationReadBytes),
    downloadRanges:count(raw.downloadRanges),
  }
  expect(BigInt(d.reusedFileBytes)+BigInt(d.reusedBlockBytes)===BigInt(d.estimatedSavingBytes)&&
    BigInt(d.literalBytes)+BigInt(d.fullTransferBytes)===BigInt(d.estimatedPayloadBytes)&&
    BigInt(d.estimatedSavingBytes)+BigInt(d.estimatedPayloadBytes)===BigInt(d.logicalBytes))
  return d
}
export function parseReport(raw:unknown):Report{
  object(raw)
  const r={} as Report
  for(const k of counters)r[k]=count(raw[k])
  for(const k of flags)r[k]=flag(raw[k])
  if(raw.contentComparison!==undefined)expect(raw.conflictPolicy==='skip-identical'||raw.conflictPolicy==='overwrite-if-different')
  if(raw.conflictPolicy==='skip'){
    r.conflictPolicy='skip'
    r.estimatedSkippedFiles=count(raw.estimatedSkippedFiles)
    r.estimatedSkippedBytes=count(raw.estimatedSkippedBytes)
    expect(BigInt(r.estimatedSkippedFiles)<=BigInt(r.files)&&BigInt(r.estimatedSkippedBytes)<=BigInt(r.payloadBytes)&&
      (r.estimatedSkippedFiles!=='0'||r.estimatedSkippedBytes==='0'))
    if(raw.estimatedWriteBytes!==undefined){
      r.estimatedWriteBytes=count(raw.estimatedWriteBytes)
      expect(r.sourceChecked&&r.destinationChecked&&!r.incomplete&&
        BigInt(r.estimatedWriteBytes)+BigInt(r.estimatedSkippedBytes)===BigInt(r.payloadBytes))
    }
  }else expect(raw.estimatedSkippedFiles===undefined&&raw.estimatedSkippedBytes===undefined&&(raw.delta!==undefined||raw.contentComparison!==undefined||raw.estimatedWriteBytes===undefined))
  const estimates=['estimatedCreatedFiles','minimumWriteBytes','maximumWriteBytes','writeBytesIfMatched'] as const
  if(raw.conflictPolicy==='skip-identical'||raw.conflictPolicy==='overwrite-if-different'){
    r.conflictPolicy=raw.conflictPolicy
    r.comparisonCandidates=count(raw.comparisonCandidates)
    r.comparisonCandidateBytes=count(raw.comparisonCandidateBytes)
    r.estimatedReplacedFiles=count(raw.estimatedReplacedFiles)
    const existing=BigInt(r.comparisonCandidates)+BigInt(r.estimatedReplacedFiles)
    const write=BigInt(r.payloadBytes)-BigInt(r.comparisonCandidateBytes)
    expect(existing<=1000000n&&(r.comparisonCandidates!=='0'||r.comparisonCandidateBytes==='0'))
    if(raw.contentComparison!==undefined){
      expect(estimates.every(k=>raw[k]===undefined)&&raw.batchToken===undefined&&raw.candidates===undefined)
      const c=r.contentComparison=readComparison(raw.contentComparison,r)
      if(c.complete&&r.errors==='0'){
        r.estimatedWriteBytes=count(raw.estimatedWriteBytes)
        expect(BigInt(r.estimatedWriteBytes)===BigInt(c.created.bytes)+BigInt(c.different.bytes))
      }else expect(raw.estimatedWriteBytes===undefined)
    }else if(r.sourceChecked&&r.destinationChecked&&!r.incomplete&&r.errors==='0'){
      r.estimatedCreatedFiles=count(raw.estimatedCreatedFiles)
      expect(existing+BigInt(r.estimatedCreatedFiles)===BigInt(r.files)&&write>=0n)
      if(r.conflictPolicy==='skip-identical'){
        r.writeBytesIfMatched=count(raw.writeBytesIfMatched)
        expect(raw.minimumWriteBytes===undefined&&raw.maximumWriteBytes===undefined&&
          r.estimatedReplacedFiles==='0'&&BigInt(r.writeBytesIfMatched)===write)
      }else{
        r.minimumWriteBytes=count(raw.minimumWriteBytes)
        r.maximumWriteBytes=count(raw.maximumWriteBytes)
        expect(raw.writeBytesIfMatched===undefined&&BigInt(r.minimumWriteBytes)===write&&r.maximumWriteBytes===r.payloadBytes)
      }
    }else expect(estimates.every(k=>raw[k]===undefined))
  }else expect((raw.conflictPolicy===undefined||raw.conflictPolicy==='skip')&&
    raw.comparisonCandidates===undefined&&raw.comparisonCandidateBytes===undefined&&raw.estimatedReplacedFiles===undefined&&
    estimates.every(k=>raw[k]===undefined))
  if(raw.availableBytes!==undefined)r.availableBytes=count(raw.availableBytes)
  if(raw.delta!==undefined){
    expect(!r.incomplete&&r.errors==='0'&&r.sourceChecked&&r.destinationChecked&&raw.conflictPolicy===undefined)
    const d=r.delta=deltaEstimate(raw.delta)
    object(raw.storage)
    expect(Array.isArray(raw.storage.volumes)&&raw.storage.volumes.length<=64)
    const s=r.storage={...storageEstimate(raw.storage),volumes:raw.storage.volumes.map(storageEstimate)}
    r.estimatedWriteBytes=count(raw.estimatedWriteBytes)
    expect(d.logicalBytes===r.logicalBytes&&s.availableBytes===r.availableBytes&&
      BigInt(d.reusedFiles)+BigInt(d.patchedFiles)+BigInt(d.fullTransferFiles)===BigInt(r.files)&&
      s.plannedWriteBytes===r.estimatedWriteBytes&&BigInt(s.plannedWriteBytes)+BigInt(d.reusedFileBytes)===BigInt(r.logicalBytes))
  }else expect(raw.storage===undefined)
  r.status=+r.errors?'BLOCKED':r.incomplete?'INCOMPLETE':+r.warnings?'WARNING':'READY'
  expect(raw.status===r.status&&Array.isArray(raw.issues)&&raw.issues.length<=100)
  const old=raw.issueGroupsComplete===undefined
  const items=raw.issues.map(row=>issue(row,old))
  const groups:Group[]=r.issueGroups=[]
  if(old){
    expect(raw.issueGroups===undefined&&raw.omittedIssues===undefined&&raw.omittedPaths===undefined)
    r.issueGroupsComplete=!r.truncated
    r.omittedPaths=String(items.filter(i=>i.entryOmitted).length)
    if(+r.omittedPaths){r.truncated=true;r.issueGroupsComplete=false}
    // Keep a late error visible even when legacy examples span more than 64 groups.
    items.sort((a,b)=>a.severity.localeCompare(b.severity))
    r.issues=items.filter(i=>{
      let g=groups.find(g=>same(i,g))
      if(!g){
        if(groups.length>=64){r.issueGroupsComplete=false;r.truncated=true;return false}
        g={origin:i.origin,severity:i.severity,code:i.code,count:'0',retained:'0'}
        groups.push(g)
      }
      g.retained=g.count=String(+g.count+1)
      return true
    })
  }else{
    r.issues=items
    r.issueGroupsComplete=flag(raw.issueGroupsComplete)
    r.omittedPaths=count(raw.omittedPaths)
    expect(Array.isArray(raw.issueGroups)&&raw.issueGroups.length<=64)
    for(const row of raw.issueGroups){
      object(row)
      const g={...key(row),count:count(row.count),retained:count(row.retained)}
      expect(+g.count&&BigInt(g.count)>=BigInt(g.retained)&&!groups.some(prev=>same(prev,g)))
      expect(+g.retained===items.filter(i=>same(i,g)).length)
      groups.push(g)
    }
  }
  const remaining={ERROR:BigInt(r.errors),WARNING:BigInt(r.warnings)}
  let shown=0
  for(const g of groups){
    remaining[g.severity]-=BigInt(g.count)
    shown+=+g.retained
  }
  expect(shown===r.issues.length&&Object.values(remaining).every(n=>n>=0n&&(!r.issueGroupsComplete||!n)))
  const omitted=BigInt(r.errors)+BigInt(r.warnings)-BigInt(shown)
  r.omittedIssues=count(String(omitted))
  const missing=BigInt(r.omittedPaths)-BigInt(r.issues.filter(i=>i.entryOmitted).length)
  expect(missing>=0n&&missing<=omitted&&(r.truncated||(!omitted&&!+r.omittedPaths)))
  expect(old||r.omittedIssues===raw.omittedIssues)
  return r
}

export function saveReport(report:Report){
  const link=document.createElement('a')
  const stamp=new Date().toISOString().slice(0,19).replace(/[-:]/g,'')
  link.download='netdisk-preflight-'+stamp+'Z.json'
  link.href=URL.createObjectURL(new Blob([JSON.stringify(report,null,2)],{type:'application/json'}))
  try{link.click()}finally{setTimeout(()=>URL.revokeObjectURL(link.href),1000)}
}
