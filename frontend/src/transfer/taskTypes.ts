export const kinds={BATCH_UPLOAD:'批量上传',DOWNLOAD_AND_EXTRACT:'下载并解压'}
export const states={
  QUEUED:'排队中',RUNNING:'运行中',STOPPING:'正在停止',SUCCEEDED:'已完成',
  FAILED:'失败',STOPPED:'已停止',UNCERTAIN:'结果待核实'
}
export type Kind=keyof typeof kinds
export type State=keyof typeof states
interface LinkStats {symbolic:string;hard:string;copiedSymbolic:string;copiedHard:string;copiedBytes:string}
interface SkipStats {files:string;bytes:string}
export type Comparison='skip-identical'|'overwrite-if-different'
export function requestedComparison(input:object):Comparison|undefined{
  if('deltaDestination' in input)return 'overwrite-if-different'
  if('incrementalDestination' in input||'resumeDestination' in input){
    const policy=(('resumeDestination' in input?input.resumeDestination:input.incrementalDestination) as {policy?:unknown})?.policy
    return policy==='skip-identical'||policy==='overwrite-if-different'?policy:undefined
  }
  return 'skipIdenticalDestination' in input?'skip-identical':
    'overwriteIfDifferentDestination' in input?'overwrite-if-different':undefined
}
interface IncrementalStats {
  delta?:{patchedFiles:string;reusedBlocks:string;reusedBytes:string;literalBytes:string;signatureBytes:string;instructionBytes:string;fallbackFiles:string}
  selected:SkipStats;reused:SkipStats;transferred:SkipStats;sourceRead:string;destinationRead:string;planSha256:string
}
interface Receipt {incremental?:IncrementalStats;conflictPolicy?:Comparison;created?:SkipStats;replaced?:SkipStats;skipped?:SkipStats;links?:LinkStats;archiveSize:string;extractedSize:string;fileCount:string;directoryCount:string;sha256:string}
export interface Task {
  taskId:string
  instanceId?:string
  displayName?:string
  nameVersion?:number
  limitVersion?:number
  limitBytesPerSecond?:number
  effectiveLimitBytesPerSecond?:number
  throttleWaitMs?:number
  rateLimited?:boolean
  deltaPhase?:string
  archiveResume?:{id:string;previousTask:string;canResume:boolean;retainedFiles:number;retainedBytes:number}
  proxyType?:"http"|"socks5"
  tlsHelloRecordBytes?:number
  hidden?:boolean
  kind:Kind
  state:State
  createdAtMs:number
  startedAtMs?:number
  finishedAtMs?:number
  errorCode?:string
  peerProtocol?:'http'|'grpc'
  skipExisting?:boolean
  conflictPolicy?:Comparison
  comparedBytes?:string
  skipping?:SkipStats
  confirmed?:boolean
  receiptId?:string
  receiptRecovered?:boolean
  restored?:boolean
  progressIncomplete?:boolean
  canVerify?:boolean
  archiveReceipt?:Receipt
  verifiedHttpsUpload?:{confirmed:boolean;receipt?:Receipt;publishedFiles?:string}
  archivePull?:{protocol:'http'|'grpc';confirmed:boolean;digestVerified:boolean;receipt?:Receipt;publishedFiles?:string}
  publishedFiles?:string
  progress:{
    currentFile:string
    currentFileBytes:string
    currentFileSize?:string
    transferredBytes:string
    processedBytes:string
    processedFiles:number
    totalFiles?:number
    receivedFiles?:number
  }
}
export const active=(t:Task)=>['QUEUED','RUNNING','STOPPING'].includes(t.state)
export function taskName(input:string){
  const text=input.replace(/^\p{Zs}+|\p{Zs}+$/gu,'')
  if(/[\p{Cc}\p{Cs}\p{Zl}\p{Zp}]/u.test(text)||[...text].length>64)return undefined
  return text
}
export function matchesSearch(task:Task,search:string){
  const fold=(s:string)=>s.replace(/[A-Z]/g,c=>c.toLowerCase())
  const key=fold(search)
  return !key||task.taskId.includes(key)||fold(task.displayName??'').includes(key)
}
export function checkTask(value:any,id?:string):Task{
  if(!value||!Object.hasOwn(states,value.state)||!Object.hasOwn(kinds,value.kind)||
     !/^[a-f0-9]{32}$/.test(value.taskId)||id&&value.taskId!==id||
     !Number.isSafeInteger(value.createdAtMs)||!Number.isSafeInteger(value.progress?.processedFiles)||
     ![value.progress.transferredBytes,value.progress.processedBytes,value.progress.currentFileBytes]
       .every(n=>typeof n==='string'&&/^\d+$/.test(n)))throw new Error('任务响应不完整，请刷新任务列表。')
  if(value.instanceId!==undefined&&(typeof value.instanceId!=='string'||!/^[a-f0-9]{32}$/.test(value.instanceId))||
     value.hidden!==undefined&&(typeof value.hidden!=='boolean'||!value.instanceId)||
     value.hidden&&(active(value)||value.state==='UNCERTAIN'))throw new Error('任务管理信息无效，请刷新。')
  if(value.limitVersion!==undefined&&(
    ![value.limitVersion,value.limitBytesPerSecond,value.effectiveLimitBytesPerSecond,value.throttleWaitMs].every(
      n=>Number.isSafeInteger(n)&&n>=0)||value.limitVersion>0xffffffff||typeof value.rateLimited!=='boolean'
  ))throw new Error('任务限速信息无效，请刷新。')
  if((value.displayName!==undefined||value.nameVersion!==undefined)&&
     (!value.instanceId||typeof value.displayName!=='string'||taskName(value.displayName)!==value.displayName||
      !Number.isSafeInteger(value.nameVersion)||value.nameVersion<0||value.nameVersion>0xffffffff||
      value.displayName&&!value.nameVersion))throw new Error('任务名称信息无效，请刷新。')
  const resume=value.archiveResume
  if(resume!==undefined&&(!resume||typeof resume.id!=='string'||!/^[0-9a-f]{32}$/.test(resume.id)||
      typeof resume.previousTask!=='string'||(resume.previousTask!==''&&!/^[0-9a-f]{32}$/.test(resume.previousTask))||
      typeof resume.canResume!=='boolean'||![resume.retainedFiles,resume.retainedBytes].every(n=>Number.isSafeInteger(n)&&n>=0)))
    throw new Error('归档续传状态无效')
  if([value.restored,value.progressIncomplete,value.canVerify].some(v=>v!==undefined&&typeof v!=='boolean')||
      value.canVerify&&(!value.receiptId||value.state!=='UNCERTAIN')||
      value.restored&&active(value))throw new Error('任务恢复信息无效，请刷新。')
  const pull=value.archivePull, grpc=value.peerProtocol==='grpc'
  const verified=value.verifiedHttpsUpload
  const r=pull?.receipt??verified?.receipt??value.archiveReceipt
  const decimal=(v:unknown)=>typeof v==='string'&&/^\d+$/.test(v)
  function validSkips(s:SkipStats){
    return s&&[s.files,s.bytes].every(v=>typeof v==='string'&&/^(0|[1-9]\d{0,19})$/.test(v))&&
      +s.files<=1000000&&+s.bytes<=2**40&&(+s.files>0||s.bytes==='0')
  }
  if(value.skipExisting!==undefined&&(value.skipExisting!==true||!grpc&&!verified&&!pull||
      value.confirmed||pull?.confirmed||verified?.confirmed||r?.links)||
      value.skipping!==undefined&&(!pull||!value.skipExisting||!validSkips(value.skipping))||
      r&&Boolean(value.skipExisting)!==(r.skipped!==undefined)||
      r?.skipped!==undefined&&(!validSkips(r.skipped)||!decimal(r.fileCount)||!decimal(r.extractedSize)||
        +r.skipped.files>+r.fileCount||+r.skipped.bytes>+r.extractedSize||
        +r.skipped.files===+r.fileCount&&+r.skipped.bytes!==+r.extractedSize))
    throw new Error('跳过统计与任务不一致，请核对归档回执。')
  const policy=value.conflictPolicy
  if(policy!==undefined&&(!value.skipExisting||!['skip-identical','overwrite-if-different'].includes(policy))||
      value.comparedBytes!==undefined&&(!policy||!pull||!active(value)||!decimal(value.comparedBytes)||+value.comparedBytes>2**40)||
      r&&(r.conflictPolicy!==policy||(policy===undefined?r.created!==undefined||r.replaced!==undefined:
        !validSkips(r.created)||!validSkips(r.replaced)||policy==='skip-identical'&&r.replaced.files!=='0'||
        BigInt(r.created.files)+BigInt(r.skipped.files)+BigInt(r.replaced.files)!==BigInt(r.fileCount)||
        BigInt(r.created.bytes)+BigInt(r.skipped.bytes)+BigInt(r.replaced.bytes)!==BigInt(r.extractedSize))))
    throw new Error('内容比较策略或统计与回执不一致，请核对目标文件。')
  if(r?.incremental!==undefined){
    const s=r.incremental
    if(!s||!policy||r.links||r.skipped?.files!=='0'||!validSkips(s.selected)||!validSkips(s.reused)||!validSkips(s.transferred)||
        s.transferred.files!==r.fileCount||s.transferred.bytes!==r.extractedSize||!decimal(s.sourceRead)||
        !decimal(s.destinationRead)||BigInt(s.sourceRead)<BigInt(s.reused.bytes)||BigInt(s.destinationRead)<BigInt(s.reused.bytes)||
        (s.delta===undefined?s.sourceRead!==s.destinationRead||BigInt(s.sourceRead)>BigInt(s.selected.bytes):
          !s.delta||policy!=='overwrite-if-different'||![s.delta.patchedFiles,s.delta.reusedBlocks,s.delta.reusedBytes,s.delta.literalBytes,s.delta.signatureBytes,s.delta.instructionBytes,s.delta.fallbackFiles].every(decimal)||
          BigInt(s.delta.patchedFiles)+BigInt(s.delta.fallbackFiles)>BigInt(r.fileCount)||
          BigInt(s.delta.reusedBytes)+BigInt(s.delta.literalBytes)>BigInt(r.extractedSize))||
        BigInt(s.reused.files)+BigInt(r.fileCount)!==BigInt(s.selected.files)||BigInt(s.selected.files)>100000n||
        BigInt(s.reused.bytes)+BigInt(r.extractedSize)!==BigInt(s.selected.bytes)||!(/^[a-f0-9]{64}$/.test(s.planSha256)))
      throw new Error('增量传输统计与回执不一致，请核对目标文件。')
  }
  if(r?.links!==undefined){
    const s=r.links
    if(!s||![s.symbolic,s.hard,s.copiedSymbolic,s.copiedHard,s.copiedBytes].every(decimal)||
      Number(s.symbolic)+Number(s.hard)>1000000||Number(s.copiedSymbolic)>Number(s.symbolic)||
      Number(s.copiedHard)>Number(s.hard)||Number(s.copiedBytes)>2**40)
      throw new Error('链接回执无效，请检查目标文件。')
  }
  if((value.receiptId!==undefined||value.receiptRecovered!==undefined)&&(
      !grpc&&!verified||typeof value.receiptId!=='string'||!/^[a-f0-9]{32}$/.test(value.receiptId)||
      typeof value.receiptRecovered!=='boolean'||value.receiptRecovered&&!['SUCCEEDED','FAILED'].includes(value.state)))
    throw new Error('回执编号或核实状态无效，请刷新。')
  if(verified!==undefined&&(!verified||value.kind!=='BATCH_UPLOAD'||value.peerProtocol!=='http'||
      typeof verified.confirmed!=='boolean'||value.archiveReceipt!==undefined||value.confirmed!==undefined||
      value.publishedFiles!==undefined||pull!==undefined||
      verified.publishedFiles!==undefined&&(value.state!=='FAILED'||!decimal(verified.publishedFiles)||
        Number(verified.publishedFiles)>value.progress.processedFiles||value.errorCode!=='PARTIAL_PUBLICATION')))
    throw new Error('HTTPS 上传回执不完整，请检查目标目录。')
  if(pull!==undefined&&(!pull||value.kind!=='DOWNLOAD_AND_EXTRACT'||
      !['http','grpc'].includes(pull.protocol)||typeof pull.confirmed!=='boolean'||
      typeof pull.digestVerified!=='boolean'||pull.digestVerified&&value.state!=='SUCCEEDED'||
      value.peerProtocol!==undefined||value.confirmed!==undefined||value.archiveReceipt!==undefined||
      value.publishedFiles!==undefined||value.progress.receivedFiles!==undefined||
      pull.publishedFiles!==undefined&&(value.state!=='FAILED'||!decimal(pull.publishedFiles)||
        Number(pull.publishedFiles)>value.progress.processedFiles||value.errorCode!=='PARTIAL_EXTRACTION')))
    throw new Error('拉取回执不完整，请检查保存目录。')
  if(value.peerProtocol!==undefined&&(value.kind!=='BATCH_UPLOAD'||(!grpc&&value.peerProtocol!=='http'))||
    grpc&&typeof value.confirmed!=='boolean'||((grpc||verified!==undefined||pull!==undefined)&&value.state==='SUCCEEDED')!==(r!==undefined)||
    r!==undefined&&(!r||typeof r.sha256!=='string'||!/^[a-f0-9]{64}$/.test(r.sha256)||
      !decimal(r.directoryCount)||r.archiveSize!==value.progress.transferredBytes||r.archiveSize==='0'||
      r.extractedSize!==value.progress.processedBytes||r.fileCount!==String(value.progress.processedFiles)||
      !pull&&value.progress.processedFiles!==value.progress.receivedFiles)||
    value.publishedFiles!==undefined&&(!grpc||!decimal(value.publishedFiles)||value.errorCode!=='PARTIAL_PUBLICATION'))
    throw new Error('任务回执不完整，请检查目标文件。')
  return value
}
export function explanation(task:Task){
  if(task.errorCode==='HISTORY_UNAVAILABLE')return '任务记录保存失败。请检查目标文件和服务器存储，避免重复传输。'
  if(task.errorCode==='SERVER_RESTARTED')return task.progressIncomplete?
    '服务器重启，任务已中断。请检查目标目录中已写入的内容。':'服务器重启，任务已停止，未提交。'
  if(task.state==='UNCERTAIN'&&task.receiptId&&task.canVerify===false)
    return '当前服务器无法核实原协议的回执。请检查目标目录，避免重复上传。'
  if(task.state==='UNCERTAIN'&&task.errorCode==='PUBLICATION_UNCERTAIN')
    return '接收端无法确认文件是否已全部发布。请检查目标目录，避免重复上传或覆盖已有文件。'
  if(task.state==='UNCERTAIN'&&task.receiptId)return '未确认接收结果。可在任务详情中核实回执，核实前请勿重复上传。'
  if(task.state==='UNCERTAIN')return '未收到可靠的上传回执。请核对目标文件后再决定是否重新上传。'
  if(task.state==='STOPPED')return '已停止。请检查保存目录，已写入的内容可能保留。'
  if(task.state!=='FAILED')return ''
  switch(task.errorCode){
    case 'BUSY':return '服务器繁忙，请稍后再试。'
    case 'PARTIAL_PUBLICATION':return '目标服务器已发布 '+(task.verifiedHttpsUpload?.publishedFiles??task.publishedFiles)+' 个文件。请核对目录后再重试。'
    case 'PARTIAL_EXTRACTION':return '已发布 '+task.archivePull?.publishedFiles+' 个文件，请核对保存目录后再重试。'
    case 'DIGEST_MISMATCH':return '归档 SHA-256 与预期不符，未发布文件。'
    case 'DESTINATION_CONTENT_MISMATCH':return '同名文件内容不同，已停止。请核对后再选择是否覆盖。'
    case 'DESTINATION_CHANGED':return '比较期间目标文件发生变化，请检查后重试。'
    case 'DESTINATION_COMPARE_FAILED':return '无法比较同名文件，请检查目标文件的读取权限和占用情况。'
    case 'PEER_REJECTED':return task.archivePull?'源网盘拒绝了下载，请检查权限、路径和压缩配置。':'目标服务器拒绝了上传，请检查权限、同名文件和压缩格式。'
    case 'EXTRACTION_FAILED':return '下载或解包失败，请检查来源、压缩格式和保存目录。'
    case 'UPLOAD_FAILED':return '上传失败，请检查源文件和目标服务器。'
    default:return '任务失败，请检查服务器和目标文件。'
  }
}
