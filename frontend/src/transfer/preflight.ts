import {onBeforeUnmount,ref} from 'vue'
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
  let active:AbortController|undefined
  function reset(){
    active?.abort()
    active=undefined
    running.value=false
    report.value=undefined
    scanned.value=failure.value=''
  }
  onBeforeUnmount(reset)
  async function inspect(kind:'source'|'upload'|'extract',body:unknown){
    reset()
    const controller=active=new AbortController()
    running.value=true
    try{
      const source=kind==='source'
      const response=await fetch(source?'/service/file/archive/preflight/source':'/service/transfer/preflight/'+kind,{
        method:'POST',cache:'no-store',redirect:'error',signal:controller.signal,
        headers:{...auth(),'Content-Type':'application/json'},body:JSON.stringify(body)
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
            if(active===controller)scanned.value=batch.scanned
            result=batch.summary
          }
        }
        if(text)throw new Error()
      }else result=await response.json()
      if(!result||!['READY','WARNING','BLOCKED','INCOMPLETE'].includes(result.status)||
        !Array.isArray(result.issues)||result.issues.length>100)throw new Error()
      if(active===controller)report.value=result
    }catch{
      if(active===controller)failure.value='未能完成预检，请检查登录状态、两端版本及路径，稍后重试。'
    }finally{if(active===controller)running.value=false}
  }
  return {report,running,scanned,failure,reset,inspect}
}
