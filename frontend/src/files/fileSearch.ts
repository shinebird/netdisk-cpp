import {computed,ref,shallowRef,triggerRef,watch,type Ref} from 'vue'
import {explain,query} from './fileApi'
import {entry,ndjson,readEntries,type Entry} from './fileList'
import {pageSize} from './directory'

const fold=(s:string)=>s.replace(/[A-Z]/g,c=>c.toLowerCase())
const reasons=new Map([
  ['COMPLETED','搜索完成'],['RESULT_LIMIT','达到结果上限，仅显示部分结果'],
  ['DEPTH_LIMIT','达到目录深度上限，未搜索更深的目录'],['SCAN_LIMIT','达到扫描上限，仅显示部分结果']
])
function invalid():never{
  throw new Error('搜索进度或结束记录不正确')
}
function count(value:unknown){
  if(typeof value!=='string'||!/^(0|[1-9]\d{0,6})$/.test(value))invalid()
  return Number(value)
}

export function containing(path:string){
  const parts=path.replaceAll('\\','/')
  const parent=parts.slice(0,parts.lastIndexOf('/'))
  return /^[a-z]:$/i.test(parent)?parent+'/':parent||'/'
}

// Preview only. The server derives and validates every archive name independently.
function normalized(path:string){
  return path.replaceAll('\\','/').replace(/\/+/g,'/').replace(/\/\.(?=\/|$)/g,'').replace(/\/$/,'')
}
export function archivePreview(selected:Map<string,Entry>,base:string){
  const prefix=normalized(base)+'/'
  const names:string[]=[]
  for(const item of selected.values()){
    const path=normalized(item.absolutePath)
    if(!path.startsWith(prefix))return []
    names.push(path.slice(prefix.length)+(item.isDirectory?'/':''))
    if(names.length===20)break
  }
  return names
}

export function archiveConflict(selected:Map<string,Entry>,relative=false){
  if(selected.size<2)return ''
  const names=new Set<string>(),dirs=new Set<string>()
  for(const item of selected.values()){
    if(!relative&&names.has(item.fileName))return '多个项目同名，请分开下载压缩包。'
    names.add(item.fileName)
    if(item.isDirectory)dirs.add(normalized(item.absolutePath))
  }
  for(const path of selected.keys()){
    let parent=containing(normalized(path))
    while(parent!==containing(parent)){
      if(dirs.has(parent))return '已同时选择目录和其中的项目，请取消重复选择。'
      parent=containing(parent)
    }
  }
  return ''
}

export function useFileSearch(path:Ref<string>,entries:Ref<Entry[]>,loading:Ref<boolean>,
  enabled:Ref<boolean>,signal:AbortSignal){
  const name=ref(''),kind=ref('all'),sensitive=ref(false),recursive=ref(false)
  const searching=ref(false),message=ref(''),warning=ref('')
  const results=shallowRef<Entry[]>()
  const available=computed(()=>enabled.value&&path.value!=='root')
  const filtering=computed(()=>!!name.value||kind.value!=='all')
  const shown=shallowRef<Entry[]>([])
  function filtered(){
    if(results.value)return results.value
    if(!filtering.value)return entries.value
    const text=sensitive.value?name.value:fold(name.value)
    return entries.value.filter(e=>(kind.value==='all'||e.isDirectory===(kind.value==='directory'))&&
      (sensitive.value?e.fileName:fold(e.fileName)).includes(text))
  }
  watch([entries,results,name,kind,sensitive],()=>{shown.value=filtered()},{flush:'sync',immediate:true})
  function update(previous:Entry,info:Entry){
    const source=results.value??entries.value
    const index=source.indexOf(previous)
    const visible=shown.value.indexOf(previous)
    if(index<0||visible<0)return false
    source[index]=info
    if(source!==shown.value)shown.value[visible]=info
    // Keep selection and page while re-sorting the same array after an attribute refresh.
    triggerRef(shown)
    return true
  }
  let active:AbortController|undefined
  function stop(){
    active?.abort()
    active=undefined
    searching.value=false
    message.value=''
    warning.value=''
    results.value=undefined
  }
  function clear(){
    stop()
    name.value=''
    kind.value='all'
    sensitive.value=recursive.value=false
  }
  watch([name,kind,sensitive,recursive],stop,{flush:'sync'})
  watch(loading,busy=>{if(busy)clear()},{flush:'sync'})
  signal.addEventListener('abort',stop,{once:true})

  async function search(){
    if(!available.value||!recursive.value||!name.value||loading.value||signal.aborted)return
    stop()
    if(new TextEncoder().encode(name.value).length>256){
      warning.value='关键词不能超过 256 个 UTF-8 字节'
      return
    }
    const request=active=new AbortController()
    const limit=1000
    searching.value=true
    results.value=[]
    message.value='正在搜索子目录…'
    let scanned=0,skipped=0,summary=''
    try{
      const response=await query('search',path.value,request.signal,{name:name.value,type:kind.value,
        recursive:true,caseSensitive:sensitive.value,limit})
      const rows=await readEntries(ndjson(response),request.signal,partial=>{
        if(active!==request)return
        if(results.value&&results.value.length<pageSize)results.value=partial.slice(0,pageSize)
        message.value='正在搜索 · 已找到 '+partial.length+' 项'
      },(row,received)=>{
        request.signal.throwIfAborted()
        if(row.type==='file'){
          if(received>=limit)invalid()
          return entry(row.file)
        }
        if(row.type!=='progress'&&row.type!=='end')invalid()
        const n=count(row.scanned),omitted=count(row.skipped)
        if(n<scanned||n>1000000||omitted<skipped||omitted>n||received>n||count(row.matched)!==received)invalid()
        scanned=n
        skipped=omitted
        const counts=' · 已扫描 '+n+' 项，找到 '+received+' 项，跳过 '+skipped+' 项'
        if(row.type==='progress'){
          message.value='正在搜索'+counts
          return
        }
        if(typeof row.reason!=='string'||!reasons.has(row.reason)||row.truncated!==(row.reason!=='COMPLETED')||
          (row.reason==='RESULT_LIMIT'&&received!==limit)||(row.reason==='SCAN_LIMIT'&&n!==1000000))invalid()
        summary=reasons.get(row.reason)+counts
        return 'end'
      })
      if(active!==request)return
      results.value=rows
      message.value=summary
      if(skipped)warning.value='搜索范围中有不可访问或不支持的项目，结果可能不完整。'
    }catch(e){
      if(active!==request)return
      results.value=undefined
      message.value=''
      warning.value=explain(e)+'。已恢复当前目录筛选。'
    }finally{
      if(active===request){
        active=undefined
        searching.value=false
      }
    }
  }
  return {name,kind,sensitive,recursive,searching,message,warning,results,available,filtering,shown,search,stop,clear,update}
}
