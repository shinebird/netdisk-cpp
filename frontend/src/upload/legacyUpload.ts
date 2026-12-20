import {encode,post} from '../toolApi'
import {headers,send} from './uploadApi'

export async function legacyUpload(owner:string,dir:string,file:File,signal:AbortSignal,progress:(n:number)=>void) {
  let confirmed=Boolean(await post('/service/file/checkFileExists',
    {path:dir.replace(/[\\/]$/,'')+'/'+file.name},headers(owner)))
  for(;;){
    signal.throwIfAborted()
    if(confirmed&&!confirm(file.name+' 已存在，是否覆盖？'))return false
    const info=JSON.stringify({path:encode(dir),fileName:encode(file.name),size:file.size,confirmed})
    const result=await send(owner,'/service/file/upload',file,{info},signal,progress)
    if(/^true$/i.test(result.trim()))return true
    if(confirmed||!/^false$/i.test(result.trim()))throw new Error('普通上传失败，请检查目标文件')
    confirmed=true
  }
}
