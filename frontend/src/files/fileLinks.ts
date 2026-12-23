import {computed,ref,watch,type Ref} from 'vue'
import {getFileInfo,type Entry} from './fileList'
import {explain} from './fileApi'

export function linkLabel(e:Entry){
  const info=e.linkInfo
  if(!info)return ''
  switch(info.kind){
    case 'SYMBOLIC_LINK':return '软链接'
    case 'REPARSE_POINT':return '重解析点'
    case 'OTHER':return '其他类型'
    case 'REGULAR':return (info.hardLinkCount??0n)>1n?'硬链接 ×'+info.hardLinkCount:''
    default:return ''
  }
}

export function special(e:Entry){
  return !!e.linkInfo&&e.linkInfo.kind!=='REGULAR'&&e.linkInfo.kind!=='DIRECTORY'
}

export function useSelectionLinks(selected:Map<string,Entry>,source:Ref<Entry[]>,busy:Ref<boolean>,
  preserve:Ref<boolean>,supported:Ref<boolean>,lifetime:AbortSignal){
  const items=computed(()=>[...selected.values()])
  const canCompare=computed(()=>supported.value&&items.value.length===2&&
    items.value.every(e=>e.linkInfo?.kind==='REGULAR'))
  const conflict=computed(()=>{
    if(items.value.some(e=>special(e)&&e.linkInfo?.kind!=='SYMBOLIC_LINK'))
      return '所选项目中有不能打包的重解析点或特殊文件。'
    if(!preserve.value&&items.value.some(special))
      return '请启用打包时保留链接，并同时选中目标文件，或取消选择软链接。'
    return ''
  })
  // Suggest only a literal sibling from the current listing. Never resolve a path on the server.
  const suggestion=computed(()=>{
    if(!preserve.value)return
    const selectedLinks=items.value.filter(e=>e.linkInfo?.kind==='SYMBOLIC_LINK'&&e.linkInfo.target)
    if(!selectedLinks.length)return
    const known=new Map(source.value.map(e=>[e.absolutePath,e]))
    for(const link of selectedLinks){
      const target=link.linkInfo!.target!.replace(/^(\.\/)+/,'')
      if(!target||target.includes('/')||target==='.'||target==='..')continue
      const sibling=link.absolutePath.slice(0,link.absolutePath.lastIndexOf('/')+1)+target
      const entry=known.get(sibling)
      if(entry&&!selected.has(sibling)&&entry.fileName===target&&
        (entry.linkInfo?.kind==='REGULAR'||entry.linkInfo?.kind==='SYMBOLIC_LINK'))return {link,entry}
    }
  })
  const comparing=ref(false),comparison=ref('')
  let active:AbortController|undefined
  watch([items,busy],()=>{
    active?.abort()
    active=undefined
    comparing.value=false
    comparison.value=''
  },{flush:'sync'})
  async function compare(){
    if(busy.value||!canCompare.value||comparing.value)return
    const [a,b]=items.value
    const controller=active=new AbortController()
    const signal=AbortSignal.any([controller.signal,lifetime])
    comparison.value=''
    comparing.value=true
    try{
      const info=await getFileInfo(a.absolutePath,signal,true,b.absolutePath)
      if(!signal.aborted)comparison.value=info.sameFile?'两个名称指向同一个文件。':'两个名称指向不同文件。'
    }catch(e){
      if(!signal.aborted)comparison.value=explain(e)
    }finally{
      if(active===controller){
        active=undefined
        comparing.value=false
      }
    }
  }
  return {canCompare,comparison,comparing,compare,suggestion,conflict}
}
