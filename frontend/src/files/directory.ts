import {onMounted,ref,shallowRef} from 'vue'
import type {Capabilities} from '../toolApi'
import {discoverFiles,explain} from './fileApi'
import {listFiles,type Entry} from './fileList'

export const pageSize=100

export function useDirectory(signal:AbortSignal,configure:(caps?:Capabilities)=>void){
  const path=ref('root'),target=ref(''),requested=ref('root')
  const entries=shallowRef<Entry[]>([]),preview=shallowRef<Entry[]>([])
  const loading=ref(true),loaded=ref(false),received=ref(0),error=ref(''),cancelled=ref(false)
  const canInspect=ref(false),inspectLinks=ref(false),canShowLinks=ref(false),canCompare=ref(false)
  let capabilities:ReturnType<typeof discoverFiles>|undefined
  function discover(){
    return capabilities??=discoverFiles(signal).then(caps=>{
      signal.throwIfAborted()
      canInspect.value=caps?.getFileInfo===true
      canShowLinks.value=canInspect.value&&caps?.listFiles===true&&caps.fileLinks?.version===1&&caps.fileLinks.inspect===true
      canCompare.value=canShowLinks.value&&caps?.fileLinks?.compare===true
      configure(caps)
      return caps
    }).catch(e=>{
      capabilities=undefined
      throw e
    })
  }

  let sequence=0,active:AbortController|undefined,refreshAfterList=false
  function cancel(){
    ++sequence
    active?.abort()
    active=undefined
    preview.value=[]
    loading.value=false
    cancelled.value=true
    refreshAfterList=false
    target.value=path.value==='root'?'':path.value
  }

  async function list(next:string,inspect=inspectLinks.value){
    if(signal.aborted)return
    const id=++sequence
    active?.abort()
    const controller=active=new AbortController()
    const input=target.value
    requested.value=next
    loading.value=true
    received.value=0
    preview.value=[]
    error.value=''
    cancelled.value=false
    refreshAfterList=false
    try{
      const caps=await discover()
      controller.signal.throwIfAborted()
      const rows=await listFiles(next,caps?.listFiles===true,controller.signal,partial=>{
        if(id!==sequence)return
        received.value=partial.length
        if(preview.value.length<pageSize)preview.value=partial.slice(0,pageSize)
      },inspect)
      if(id!==sequence)return
      inspectLinks.value=inspect
      entries.value=rows
      loaded.value=true
      path.value=next
      if(target.value===input)target.value=next==='root'?'':next
    }catch(e){
      if(id===sequence)error.value=explain(e)
    }finally{
      if(id===sequence){
        active=undefined
        preview.value=[]
        loading.value=false
        if(refreshAfterList&&!error.value)void list(next)
      }
    }
  }

  function parent(){
    const current=path.value.replaceAll('\\','/').replace(/\/$/,'')
    const i=current.lastIndexOf('/')
    const next=i<0?'root':current.slice(0,i)||'/'
    void list(/^[a-z]:$/i.test(next)?next+'/':next)
  }
  function refresh(dir:string){
    if(loading.value){
      if(dir===requested.value)refreshAfterList=true
    }else if(dir===path.value)void list(dir)
  }
  signal.addEventListener('abort',cancel,{once:true})
  onMounted(()=>void list('root'))
  return {path,target,requested,entries,preview,loading,loaded,received,error,cancelled,
    list,cancel,parent,refresh,canInspect,inspectLinks,canShowLinks,canCompare}
}
