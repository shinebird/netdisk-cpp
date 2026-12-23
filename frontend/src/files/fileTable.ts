import {computed,ref,shallowReactive,watch,type Ref} from 'vue'
import {pageSize} from './directory'
import type {Entry} from './fileList'

export const title=(e:Entry)=>e.fileName||e.absolutePath
export const drive=(e:Entry)=>/^[a-z]:[\\/]?$/i.test(e.absolutePath)||e.absolutePath==='/'
const ext=(e:Entry)=>title(e).split('.').pop()||''
const names=new Intl.Collator('zh-CN',{numeric:true})
const extensions=new Intl.Collator()
const compare=(a:bigint,b:bigint)=>a<b?-1:a>b?1:0
const units=['B','KiB','MiB','GiB','TiB','PiB','EiB']
const sizes=new Intl.NumberFormat('zh-CN',{maximumFractionDigits:2})
const dates=new Intl.DateTimeFormat('zh-CN',{dateStyle:'short',timeStyle:'medium',hour12:false})

export function size(e:Entry){
  if((e.isDirectory&&!drive(e))||(e.linkInfo&&!e.isDirectory&&e.linkInfo.kind!=='REGULAR'))return '—'
  if(e.fileSize===null)return '无法获取'
  let unit=0,scale=1n
  while(e.fileSize>=scale*1024n&&unit<units.length-1){
    unit++
    scale*=1024n
  }
  const hundredths=(e.fileSize*100n+scale/2n)/scale
  return sizes.format(Number(hundredths)/100)+' '+units[unit]
}

export function date(e:Entry){
  const ms=Number(e.lastModified)
  return ms&&Math.abs(ms)<=8640000000000000?dates.format(ms):'—'
}

export function useFileTable(entries:Ref<Entry[]>,directory:Ref<Entry[]>){
  const sort=ref(localStorage.getItem('sortMethod')||'byName')
  const desc=ref(localStorage.getItem('descending')==='true')
  const checks=ref(localStorage.getItem('showCheckbox')!=='false')
  const selected=shallowReactive(new Map<string,Entry>())
  const first=computed(()=>selected.size===1?selected.values().next().value:undefined)
  const page=ref(1)
  const pages=computed(()=>Math.ceil(entries.value.length/pageSize))
  const sorted=computed(()=>{
    const method=sort.value,direction=desc.value?-1:1
    return [...entries.value].sort((a,b)=>{
      const rank=Number(b.isDirectory)-Number(a.isDirectory)
      if(rank)return rank*direction
      const order=method==='bySize'?compare(a.fileSize??-1n,b.fileSize??-1n):
        method==='byDate'?compare(a.lastModified,b.lastModified):
        method==='byExt'?extensions.compare(ext(a),ext(b)):names.compare(title(a),title(b))
      return order*direction
    })
  })
  const visible=computed(()=>sorted.value.slice((page.value-1)*pageSize,page.value*pageSize))
  const allChecked=computed(()=>visible.value.length>0&&visible.value.every(e=>selected.has(e.absolutePath)))

  let original:Entry[]|undefined,savedPage=1
  watch(()=>entries.value,(rows,previous)=>{
    if(previous===directory.value){
      original=previous
      savedPage=page.value
    }
    selected.clear()
    page.value=rows===original?savedPage:1
    if(rows===directory.value)original=undefined
  },{flush:'sync'})
  function locate(path:string){
    const index=sorted.value.findIndex(e=>e.absolutePath===path)
    if(index<0)return false
    page.value=Math.floor(index/pageSize)+1
    selected.set(path,sorted.value[index])
    return true
  }
  watch([sort,desc],()=>{
    page.value=1
    localStorage.setItem('sortMethod',sort.value)
    localStorage.setItem('descending',String(desc.value))
  })
  watch(checks,v=>localStorage.setItem('showCheckbox',String(v)))

  function choose(e:Entry,add=false){
    const remove=add?selected.has(e.absolutePath):first.value===e
    if(!add)selected.clear()
    if(remove)selected.delete(e.absolutePath)
    else selected.set(e.absolutePath,e)
  }
  function togglePage(){
    const clear=allChecked.value
    for(const e of visible.value){
      if(clear)selected.delete(e.absolutePath)
      else selected.set(e.absolutePath,e)
    }
  }
  return {sort,desc,checks,selected,first,page,pages,visible,allChecked,choose,togglePage,locate}
}
