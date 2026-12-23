import {onBeforeUnmount,ref} from 'vue'
import {openPreflight,stopPreflight,observePreflight,type Snapshot,type Kind} from './preflightProgress'
import {auth} from '../toolApi'

export interface Report {
  status:'READY'|'WARNING'|'BLOCKED'|'INCOMPLETE'
  files:string; directories:string; symbolicLinks:string; hardLinks:string; skipped:string
  logicalBytes:string; payloadBytes:string; savedBytes:string; potentialSavedBytes:string
  fallbackBytes:string; availableBytes?:string; potentialKnown:boolean
  sourceChecked:boolean; destinationChecked:boolean; truncated:boolean
  errors:string; warnings:string; issues:{severity:string;code:string;entry:string}[]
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
      let result:Report|undefined
      if(source){
        const reader=response.body.pipeThrough(new TextDecoderStream()).getReader()
        let text=''
        for(;;){
          const {value,done}=await reader.read()
          if(done)break
          text+=value
          const lines=text.split('\n')
          text=lines.pop()!
          if(text.length>262144)throw new Error()
          for(const line of lines){
            if(result)throw new Error()
            const batch=JSON.parse(line)
            if(active===a&&!controller.signal.aborted)scanned.value=batch.scanned
            result=batch.summary
          }
        }
        if(text)throw new Error()
      }else result=await response.json()
      if(!result||!['READY','WARNING','BLOCKED','INCOMPLETE'].includes(result.status)||
        !Array.isArray(result.issues)||result.issues.length>100)throw new Error()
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
