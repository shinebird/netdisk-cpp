<script setup lang="ts">
import {computed,onMounted,ref,watch} from 'vue'
import ArchiveOptions from './ArchiveOptions.vue'
import {auth,bytes,capabilities,encode,legacy,post,type Profile} from './toolApi'
interface Entry {absolutePath:string;fileName:string;isDirectory:boolean;fileSize:number;fileSizeAvailable?:boolean;lastModified:number}
const entries=ref<Entry[]>([]), selected=ref<Entry[]>([]), path=ref('root'), target=ref(''), error=ref(''), loading=ref(true)
const sort=ref(localStorage.getItem('sortMethod')||'byName'), desc=ref(localStorage.getItem('descending')==='true')
const checks=ref(localStorage.getItem('showCheckbox')!=='false'), profiles=ref<Profile[]>(legacy), batch=ref(true)
const archive=ref<{method:string;level:number;codec?:string}>({method:'zip',level:9})
const progress=ref(''), uploading=ref(false), large=ref<HTMLDialogElement>(), input=ref<HTMLInputElement>()
const showLarge=ref(false)
const locationHost=location.hostname
const first=computed(()=>selected.value.length===1?selected.value[0]:undefined)
const drive=(e:Entry)=>/^[a-z]:[\\/]?$/i.test(e.absolutePath) || e.absolutePath==='/'
const title=(e:Entry)=>e.fileName || e.absolutePath
const size=(e:Entry)=>e.isDirectory&&!drive(e)?'—':e.fileSizeAvailable===false?'无法获取':bytes(e.fileSize)
const date=(e:Entry)=>e.lastModified?new Date(e.lastModified).toLocaleString('zh-CN',{hour12:false}):'—'
const sorted=computed(()=>[...entries.value].sort((a,b)=>{
  const rank=Number(b.isDirectory)-Number(a.isDirectory)
  const ext=(e:Entry)=>title(e).split('.').pop() || ''
  const order=sort.value==='bySize'?a.fileSize-b.fileSize:sort.value==='byDate'?a.lastModified-b.lastModified:
    sort.value==='byExt'?ext(a).localeCompare(ext(b)):title(a).localeCompare(title(b),'zh-CN',{numeric:true})
  return (rank||order)*(desc.value?-1:1)
}))
watch([sort,desc,checks],()=>{localStorage.setItem('sortMethod',sort.value);localStorage.setItem('descending',String(desc.value));localStorage.setItem('showCheckbox',String(checks.value))})
let sequence=0
async function list(next:string) {
  const id=++sequence
  loading.value=true;error.value=''
  try {
    const response=await fetch('/service/file/listFiles',{method:'POST',headers:{...auth(),'Content-Type':'application/json'},body:JSON.stringify({path:next})})
    if(id!==sequence)return
    if(response.status===401){location.assign('/user/login?next=/user/files');return}
    if(!response.ok)throw new Error(({403:'没有权限读取此目录',404:'找不到此目录'} as Record<number,string>)[response.status] || '读取文件列表失败（HTTP '+response.status+'）')
    const data=await response.json()
    if(!Array.isArray(data))throw new Error('无法显示服务器返回的文件列表')
    if(id===sequence){entries.value=data;selected.value=[];path.value=next;target.value=next==='root'?'':next}
  } catch(e){if(id===sequence)error.value=e instanceof TypeError?'无法连接服务器，请检查网络连接':String(e instanceof Error?e.message:e)}
  finally{if(id===sequence)loading.value=false}
}
function parent(){
  const p=path.value.replaceAll('\\','/').replace(/\/$/,'')
  const i=p.lastIndexOf('/')
  const next=i<0?'root':p.slice(0,i)||'/'
  list(/^[a-z]:$/i.test(next)?next+'/':next)
}
function choose(e:Entry,add=false){
  if(!add){selected.value=first.value===e?[]:[e];return}
  selected.value=selected.value.includes(e)?selected.value.filter(v=>v!==e):[...selected.value,e]
}
function url(route:string,extra:Record<string,string>={},multi=false){
  const targetPath=multi?JSON.stringify(selected.value.map(e=>e.absolutePath.replaceAll('\\','/'))):first.value?.absolutePath.replaceAll('\\','/') || ''
  return route+'?'+new URLSearchParams({username:auth().username,token:auth().Token,path:encode(targetPath),...extra})
}
const zip=computed(()=>{
  const {method,level,codec}=archive.value
  const options={compressMethod:method,level:String(level),...(codec?{codec}:{})}
  return first.value?.isDirectory?url('/service/file/download',{...options,useZip:'true'}):url('/service/file/batchDownload/zip',options,true)
})
async function upload(event:Event){
  const el=event.target as HTMLInputElement, files=Array.from(el.files||[])
  el.value=''
  if(!files.length||uploading.value)return
  const dir=path.value
  uploading.value=true;error.value=''
  let done=0, skipped=0, failed=0
  for(const file of files){
    try{
      let confirmed=Boolean(await post('/service/file/checkFileExists',{path:dir.replace(/[\\/]$/,'')+'/'+file.name}))
      if(confirmed&&!confirm(file.name+' 已存在，是否覆盖？')){skipped++;continue}
      for(;;){
        const ok=await new Promise<boolean>((resolve,reject)=>{
          const xhr=new XMLHttpRequest()
          xhr.open('POST','/service/file/upload')
          for(const [k,v] of Object.entries(auth()))xhr.setRequestHeader(k,v)
          xhr.setRequestHeader('info',JSON.stringify({path:encode(dir),fileName:encode(file.name),size:file.size,confirmed}))
          xhr.upload.onprogress=e=>{progress.value=file.name+' · '+(e.total?Math.round(100*e.loaded/e.total):0)+'%'}
          xhr.onload=()=>xhr.status===200 && /^(true|false)$/i.test(xhr.responseText.trim())?resolve(xhr.responseText.trim().toLowerCase()==='true'):reject()
          xhr.onerror=xhr.onabort=()=>reject()
          xhr.send(file)
        })
        if(ok){done++;break}
        if(confirmed){failed++;break}
        if(!confirm(file.name+' 已存在，是否覆盖？')){skipped++;break}
        confirmed=true
      }
    }catch{failed++}
  }
  if(dir===path.value&&done)await list(dir)
  progress.value='上传完成：成功 '+done+'，跳过 '+skipped+'，失败 '+failed; uploading.value=false
}
onMounted(async()=>{void list('root');const caps=await capabilities();if(caps){profiles.value=caps.download;batch.value=caps.batchDownloadArchive}})
</script>
<template>
<div class="heading"><h1>文件管理</h1><button class="primary" :disabled="path==='root'||uploading" @click="input?.click()">上传文件</button><input ref="input" type="file" hidden multiple @change="upload"></div>
<section class="card"><form class="pathbar" @submit.prevent="list(target.trim()||'root')"><button type="button" :disabled="path==='root'" @click="parent">上一级</button><label class="grow"><span class="sr">目录路径</span><input v-model="target" placeholder="输入目录路径"></label><button>转到</button></form>
<div class="toolbar"><div><button class="plain" @click="list('root')">根目录</button><span v-if="path!=='root'" class="crumb"> / {{ path }}</span></div><details><summary>列表设置</summary><div class="options"><label>排序方式<select v-model="sort"><option value="byName">名称</option><option value="byDate">修改时间</option><option value="bySize">大小</option><option value="byExt">扩展名</option></select></label><label><input type="checkbox" v-model="desc"> 降序</label><label><input type="checkbox" v-model="checks"> 显示复选框</label><ArchiveOptions :profiles="profiles" storage-key="downloadProfile" @change="archive=$event"/></div></details></div>
<p v-if="error" role="alert">{{ error }}</p><p v-if="progress" role="status">{{ progress }}</p>
<div class="filegrid"><div class="fileline columns"><span>名称</span><span>大小</span><span>修改时间</span></div>
<div v-for="e in sorted" :key="e.absolutePath" class="fileline" :class="{chosen:selected.includes(e)}"><div class="name">
<input v-if="checks" type="checkbox" :aria-label="'选择 '+title(e)" :checked="selected.includes(e)" @change="choose(e,true)">
<button v-if="!checks && (e.isDirectory||drive(e))" class="plain" :aria-label="'选择 '+title(e)" @click="choose(e,true)">选择</button><span class="fileglyph" :class="{folder:e.isDirectory||drive(e)}" aria-hidden="true"></span>
<button class="plain" @click="e.isDirectory||drive(e)?list(e.absolutePath):choose(e)" :title="title(e)">{{ title(e) }}</button></div><span>{{ size(e) }}</span><time>{{ date(e) }}</time></div></div>
<p v-if="!entries.length" role="status">{{ loading?'正在读取目录…':'目录为空' }}</p><footer>{{ entries.length }} 个项目</footer></section>
<section v-if="selected.length" class="card selection"><div class="heading"><h2>{{ first?title(first):'已选 '+selected.length+' 项' }}</h2><button @click="selected=[]">清除选择</button></div>
<template v-if="first"><p>{{ first.absolutePath }}</p><p>大小 {{ size(first) }} · 修改时间 {{ date(first) }}</p><button class="preview" aria-label="放大预览" @click="showLarge=true;large?.showModal()"><img :src="url('/service/preview/fileIcon')" alt="文件预览"></button></template>
<div class="actions"><a v-if="first" :href="url('/service/file/download')" download>下载</a><a v-if="first?.isDirectory" :href="url('/service/file/batchDownload',{domain:encode(locationHost)})" download>获取批量下载链接</a><a v-if="batch||first?.isDirectory" :href="zip" download>下载压缩包</a></div>
<dialog ref="large" @close="showLarge=false"><img :src="first && showLarge?url('/service/preview/fileIcon',{largeIcon:'true'}):undefined" alt="大图预览"><button @click="large?.close()">关闭</button></dialog></section>
</template>
