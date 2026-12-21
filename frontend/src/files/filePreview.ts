import {ref,watch,type Ref} from 'vue'
import {auth,encode} from '../toolApi'
import {explain,FileError} from './fileApi'

const endpoint='/service/preview/fileIcon'

export function useFilePreview(lifetime:AbortSignal,path:Ref<string>,supported:Ref<boolean>,largeIcon=false){
  const src=ref(''),error=ref(''),loading=ref(false)
  watch([path,supported],async([name,post],_,cleanup)=>{
    src.value=error.value=''
    loading.value=false
    if(!name||lifetime.aborted)return
    if(!post){
      const login=auth()
      src.value=endpoint+'?'+new URLSearchParams({username:login.username,token:login.Token,
        path:encode(name.replaceAll('\\','/')),...(largeIcon?{largeIcon:'true'}:{})})
      return
    }
    const controller=new AbortController()
    const signal=AbortSignal.any([lifetime,controller.signal])
    let url=''
    const release=()=>{
      if(url)URL.revokeObjectURL(url)
      url=''
    }
    signal.addEventListener('abort',release,{once:true})
    cleanup(()=>controller.abort())
    loading.value=true
    try{
      const response=await fetch(endpoint,{method:'POST',signal,cache:'no-store',redirect:'error',
        headers:{...auth(),'Content-Type':'application/json'},body:JSON.stringify({path:name,largeIcon})})
      if(!response.ok)throw new FileError(response.status,'无法加载预览（HTTP '+response.status+'）')
      if(response.headers.get('Content-Type')?.split(';')[0]!=='image/png')throw new Error('预览图片格式错误')
      const png=await response.blob()
      signal.throwIfAborted()
      url=URL.createObjectURL(png)
      src.value=url
    }catch(e){
      if(!signal.aborted)error.value=explain(e)
    }finally{
      if(!signal.aborted)loading.value=false
    }
  },{immediate:true})
  return {src,error,loading}
}
