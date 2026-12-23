import { requestedComparison } from './taskTypes'
import {auth} from '../toolApi'
import {checkTask,type Kind,type Task} from './taskTypes'

async function request(action:string,body:unknown,signal:AbortSignal){
  const response=await fetch('/service/transfer/'+action,{
    method:'POST',cache:'no-store',redirect:'error',
    headers:{...auth(),'Content-Type':'application/json'},
    signal:AbortSignal.any([signal,AbortSignal.timeout(15000)]),
    body:JSON.stringify(body)
  })
  if(!response.ok)throw new RequestError(response.status)
  return response.json()
}
class RequestError extends Error{
  constructor(readonly status:number){
    super(({400:'请检查路径、代理和压缩选项。',401:'登录已失效，请重新登录。',
      403:'当前账号无权操作。',404:'未找到任务，记录可能已过期。',
      409:'任务编号已存在。',429:'任务队列已满，请稍后重试。',
      503:'服务器正在停止或任务记录暂时不可用。'} as Record<number,string>)[status]||'服务器返回 HTTP '+status)
  }
}
export async function list(signal:AbortSignal):Promise<Task[]>{
  const {tasks}=await request('list',{},signal)
  if(!Array.isArray(tasks))throw new Error('无法获取任务列表。')
  return tasks.map(t=>checkTask(t))
}
export type ManagementAction='stop'|'hide'|'show'
export const outcomes={
  STOP_REQUESTED:'已请求停止',ALREADY_STOPPING:'正在停止',ALREADY_FINISHED:'已经结束',
  HIDDEN:'已隐藏',ALREADY_HIDDEN:'此前已隐藏',RESTORED:'已恢复显示',ALREADY_VISIBLE:'已在当前列表',
  NOT_FOUND:'记录不存在或已过期',STALE_INSTANCE:'任务已变化，请刷新',INVALID_STATE:'当前状态不允许操作',BUSY:'任务正忙'
}
export async function manage(action:ManagementAction,items:Task[],signal:AbortSignal){
  const tasks=items.map(({taskId,instanceId})=>({taskId,instanceId}))
  const {results}=await request('manage',{action,tasks},signal)
  if(!Array.isArray(results)||results.length!==tasks.length)throw new Error()
  return tasks.map((t,i)=>{
    const r=results[i]
    if(!r||r.taskId!==t.taskId||r.instanceId!==t.instanceId||!Object.hasOwn(outcomes,r.result))
      throw new Error()
    return r.result as keyof typeof outcomes
  })
}
export async function changeRate(task:Task,rate:number,signal:AbortSignal){
  const {taskId,instanceId,limitVersion}=task
  if(!instanceId||limitVersion===undefined)throw new Error('请刷新任务列表。')
  try{
    const result=checkTask(await request('limit',{taskId,instanceId,limitVersion,limitBytesPerSecond:rate},signal),taskId)
    if(result.instanceId!==instanceId||result.limitBytesPerSecond!==rate||
       result.limitVersion!==limitVersion+Number(rate!==task.limitBytesPerSecond))throw new Error()
    return result
  }catch(e){
    if(e instanceof RequestError&&e.status===409)throw new Error('任务或限速已变化，请重新确认。')
    throw new Error('未能确认限速是否已保存，请刷新核对。')
  }
}
export async function rename(task:Task,displayName:string,signal:AbortSignal){
  const {taskId,instanceId,nameVersion}=task
  if(!instanceId||nameVersion===undefined)throw new Error('请刷新任务列表。')
  try{
    const result=checkTask(await request('rename',{taskId,instanceId,displayName,expectedNameVersion:nameVersion},signal),taskId)
    if(result.instanceId!==instanceId||result.displayName!==displayName||
       result.nameVersion!==nameVersion+Number(displayName!==task.displayName))throw new Error()
    return result
  }catch(e){
    if(e instanceof RequestError){
      if(e.status===409)throw new Error('任务或名称已变化，请核对最新记录。')
      if(e.status===400)throw new Error('请检查任务名称。')
      throw e
    }
    throw new Error('未能确认名称是否已保存，请刷新核对。')
  }
}
export async function stop(taskId:string,signal:AbortSignal){
  return checkTask(await request('stop',{taskId},signal),taskId)
}
export async function verify(task:Task,host:string,username:string,token:string,signal:AbortSignal){
  const {taskId,receiptId}=task
  const result=checkTask(await request('verify',{taskId,receiptId,host,username,token},signal),taskId)
  if(result.receiptId!==receiptId||result.peerProtocol!==task.peerProtocol||
      result.state!=='UNCERTAIN'&&!result.receiptRecovered)throw new Error('核实响应与原任务不一致。')
  return result
}
export async function startTask(kind:Kind,input:Record<string,unknown>,signal:AbortSignal){
  const target=input.grpcTarget as {confirmed:boolean}|undefined
  const verified=input.verifiedHttpsTarget as {confirmed:boolean}|undefined
  const pull=input.peerArchive as {protocol:string;confirmed:boolean;sha256?:string}|undefined
  function accepted(value:unknown,recovered=false){
    const task=checkTask(value,taskId)
    if(input.limitBytesPerSecond!==undefined&&task.limitBytesPerSecond!==input.limitBytesPerSecond||task.conflictPolicy!==requestedComparison(input)||Boolean(task.skipExisting)!==(input.skipExistingDestination!==undefined||!!task.conflictPolicy)||task.kind!==kind||((task.displayName??'')!==(input.displayName??'')&&!(recovered&&(task.nameVersion??0)>1))||(task.peerProtocol??'http')!==(target?'grpc':'http')||
      Boolean(task.verifiedHttpsUpload)!==Boolean(verified)||
      verified&&task.verifiedHttpsUpload?.confirmed!==verified.confirmed||
      Boolean(task.archivePull)!==Boolean(pull)||
      pull&&(task.archivePull?.protocol!==pull.protocol||task.archivePull.confirmed!==pull.confirmed||
        task.archivePull.receipt&&(task.archivePull.digestVerified!==Boolean(pull.sha256)||
          pull.sha256&&task.archivePull.receipt.sha256!==pull.sha256.toLowerCase()))||
      target&&task.confirmed!==target.confirmed)throw new Error('受理任务与请求不一致。')
    return task
  }
  const taskId=crypto.randomUUID().replaceAll('-','')
  const body={...input,taskId}
  if(new TextEncoder().encode(JSON.stringify(body)).length>1024*1024)
    throw new Error('任务请求超过 1 MiB，请分批提交。')
  try{
    const prefix=input.limitBytesPerSecond===undefined?'':'limited/'
    const result=await request(prefix+(kind==='BATCH_UPLOAD'?'upload':'extract'),body,signal)
    return accepted(result)
  }catch(e){
    if(signal.aborted)throw e
    if(e instanceof RequestError&&e.status<500&&e.status!==409)throw e
    // The original call may already be running. Never submit it a second time.
    try{
      return accepted(await request('status',{taskId},signal),true)
    }catch{}
    throw new Error('未能确认是否已受理，请检查后台任务及目标文件。任务编号 '+taskId)
  }
}
