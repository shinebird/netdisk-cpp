import { requestedComparison } from './taskTypes'
import {onBeforeUnmount,ref} from 'vue'
import {openPreflight,stopPreflight,observePreflight,type Snapshot,type Kind} from './preflightProgress'
import {auth} from '../toolApi'
import {parseReport,type Report} from './preflightIssues'
export type {Report} from './preflightIssues'

// The source streams NDJSON. Peer inspection returns a single JSON object.
// Bound the encoded size of each frame, including a split UTF-8 character.
async function readReport(body:ReadableStream<Uint8Array>,source:boolean,progress:(n:string)=>void){
  const reader=body.getReader(),decoder=new TextDecoder('utf-8',{fatal:true})
  const frame=new Uint8Array(256*1024)
  let used=0,result:unknown
  for(;;){
    const {value,done}=await reader.read()
    if(done)break
    let start=0
    while(start<value.length){
      const end=source?value.indexOf(10,start):-1
      const part=value.subarray(start,end<0?value.length:end)
      if(result!==undefined||used+part.length>frame.length)throw new Error()
      frame.set(part,used)
      used+=part.length
      if(end<0)break
      const batch=JSON.parse(decoder.decode(frame.subarray(0,used)))
      if(typeof batch.scanned!=='string'||!/^\d{1,20}$/.test(batch.scanned))throw new Error()
      progress(batch.scanned)
      result=batch.summary
      used=0
      start=end+1
    }
  }
  if(source&&used)throw new Error()
  return parseReport(source?result:JSON.parse(decoder.decode(frame.subarray(0,used))))
}

export function usePreflight(){
  const report=ref<Report>(),running=ref(false),scanned=ref(''),failure=ref('')
  const progress=ref<Snapshot>(),elapsed=ref(0),cancelling=ref(false),notice=ref(''),offline=ref(false)
  let sessions=false,wss=false
  function configure(cap?:{sessionVersion?:number;cancellation?:boolean;progressWebSocket?:boolean}){
    sessions=cap?.sessionVersion===1&&cap.cancellation===true
    wss=cap?.progressWebSocket===true
  }
  type Attempt={controller:AbortController;open?:Promise<Snapshot>;timer:number;stopping?:Promise<string>}
  let active:Attempt|undefined
  function stop(a:Attempt){
    clearInterval(a.timer)
    a.controller.abort()
    // The reservation can still arrive after selection changed. Release that exact ID.
    if(a.open)return a.stopping??=stopPreflight(a.open)
  }
  function reset(){
    if(active)void stop(active)?.catch(()=>{})
    active=undefined
    running.value=cancelling.value=offline.value=false
    progress.value=report.value=undefined
    elapsed.value=0
    notice.value=scanned.value=failure.value=''
  }
  async function cancel(){
    const a=active
    if(!a||cancelling.value)return
    cancelling.value=true
    try{
      const state=await stop(a)
      if(active===a)notice.value=state==='CANCELLED'?'预检已取消。':state?'预检已结束，结果已丢弃。':'已停止等待，旧版服务器无法确认取消。'
    }catch{
      if(active===a)notice.value='已停止等待，未能确认远端预检是否停止。'
    }finally{
      if(active===a){
        active=undefined
        cancelling.value=running.value=false
      }
    }
  }
  onBeforeUnmount(reset)
  async function inspect(kind:Kind,body:unknown){
    reset()
    const controller=new AbortController(),start=performance.now()
    const a:Attempt={controller,timer:window.setInterval(()=>{elapsed.value=Math.floor((performance.now()-start)/1000)},500)}
    active=a
    running.value=true
    try{
      const headers:Record<string,string>={...auth(),'Content-Type':'application/json'}
      const payload=JSON.stringify(body)
      if(sessions){
        a.open=openPreflight(kind)
        const snapshot=await a.open
        if(controller.signal.aborted)return
        progress.value=snapshot
        headers['Netdisk-Preflight-Id']=snapshot.preflightId
        observePreflight(snapshot,controller.signal,wss,p=>{progress.value=p},v=>{offline.value=v})
      }
      const source=kind==='source'
      const response=await fetch(source?'/service/file/archive/preflight/source':'/service/transfer/preflight/'+kind,{
        method:'POST',cache:'no-store',redirect:'error',signal:controller.signal,
        headers,body:payload
      })
      if(!response.ok||!response.body)throw new Error()
      const result=await readReport(response.body,source,n=>{
        if(active===a&&!controller.signal.aborted)scanned.value=n
      })
      const expected=body&&typeof body==='object'?requestedComparison(body):undefined
      const requested=!!body&&typeof body==='object'&&'compareContent' in body&&body.compareContent===true
      if(requested!==!!result.contentComparison)throw new Error()
      const incremental=body&&typeof body==='object'&&('deltaDestination' in body||'incrementalDestination' in body||'resumeDestination' in body)
      if(incremental){
        if(result.delta?result.delta.block!==('deltaDestination' in body||('resumeDestination' in body&&(body.resumeDestination as {delta:boolean}).delta)):!result.incomplete&&!+result.errors)throw new Error()
      }else if(result.delta||(result.conflictPolicy==='skip'?undefined:result.conflictPolicy)!==expected)throw new Error()
      if((result.conflictPolicy==='skip')!==Boolean(body&&typeof body==='object'&&'skipExistingDestination' in body))throw new Error()
      if(active===a&&!controller.signal.aborted)report.value=result
    }catch{
      if(active===a&&!controller.signal.aborted)failure.value='未能完成预检，请检查登录状态、两端版本及路径，稍后重试。'
      if(!controller.signal.aborted)void stop(a)?.catch(()=>{})
    }finally{
      if(active===a&&!cancelling.value){
        clearInterval(a.timer)
        controller.abort()
        active=undefined
        running.value=false
      }
    }
  }
  return {report,running,scanned,failure,reset,inspect,configure,progress,elapsed,notice,cancel,cancelling,offline}
}
