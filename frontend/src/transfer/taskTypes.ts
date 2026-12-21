export const kinds={BATCH_UPLOAD:'批量上传',DOWNLOAD_AND_EXTRACT:'下载并解压'}
export const states={
  QUEUED:'排队中',RUNNING:'运行中',STOPPING:'正在停止',SUCCEEDED:'已完成',
  FAILED:'失败',STOPPED:'已停止',UNCERTAIN:'结果待核实'
}
export type Kind=keyof typeof kinds
export type State=keyof typeof states
export interface Task {
  taskId:string
  kind:Kind
  state:State
  createdAtMs:number
  startedAtMs?:number
  finishedAtMs?:number
  errorCode?:string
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
export function checkTask(value:any,id?:string):Task{
  if(!value||!Object.hasOwn(states,value.state)||!Object.hasOwn(kinds,value.kind)||
     !/^[a-f0-9]{32}$/.test(value.taskId)||id&&value.taskId!==id||
     !Number.isSafeInteger(value.createdAtMs)||!Number.isSafeInteger(value.progress?.processedFiles)||
     ![value.progress.transferredBytes,value.progress.processedBytes,value.progress.currentFileBytes]
       .every(n=>typeof n==='string'&&/^\d+$/.test(n)))throw new Error('任务响应不完整，请刷新任务列表。')
  return value
}
export function explanation(task:Task){
  if(task.state==='UNCERTAIN')return '未收到可靠的上传回执。请核对目标文件后再决定是否重新上传。'
  if(task.state==='STOPPED')return '已停止。请检查保存目录，已写入的内容可能保留。'
  if(task.state!=='FAILED')return ''
  switch(task.errorCode){
    case 'BUSY':return '服务器繁忙，请稍后再试。'
    case 'PEER_REJECTED':return '目标服务器拒绝了上传，请检查权限和目标路径。'
    case 'EXTRACTION_FAILED':return '下载或解包失败，请检查来源、压缩格式和保存目录。'
    case 'UPLOAD_FAILED':return '上传失败，请检查源文件和目标服务器。'
    default:return '任务失败，请检查服务器和目标文件。'
  }
}
