import type {Request} from './hash.worker'

interface Segment {buffer:ArrayBuffer;part:string;prefix:string;end:number}

export class SourceError extends Error {}

export class HashClient {
  interrupted=false
  private worker=new Worker(new URL('./hash.worker.ts',import.meta.url),{type:'module'})
  private pending?:Segment
  private offset=-1
  private digest=''
  private run<T>(request:Request,signal:AbortSignal,progress?:(n:number)=>void) {
    return new Promise<T>((resolve,reject)=>{
      signal.throwIfAborted()
      const cleanup=()=>{
        signal.removeEventListener('abort',abort)
        this.worker.onmessage=this.worker.onerror=this.worker.onmessageerror=null
      }
      const abort=()=>{this.interrupted=true;cleanup();reject(signal.reason)}
      signal.addEventListener('abort',abort,{once:true})
      this.worker.onerror=this.worker.onmessageerror=()=>{
        cleanup()
        reject(new Error('无法加载校验模块，请刷新后重试'))
      }
      this.worker.onmessage=({data})=>{
        if(data.progress!==undefined){progress?.(data.progress);return}
        cleanup()
        if(data.error)reject(new SourceError(data.error))
        else resolve(data)
      }
      this.worker.postMessage(request)
    })
  }

  async match(file:File,end:number,prefix:string,step:number,signal:AbortSignal,progress:(n:number)=>void) {
    if(this.pending?.end===end){
      await this.run({op:'accept',end,digest:prefix},signal)
      this.offset=end
      this.digest=prefix
      this.pending=undefined
    }else if(this.offset!==end){
      this.pending=undefined
      const result=await this.run<{digest:string}>({op:'restore',file,end,step},signal,progress)
      this.digest=result.digest
      this.offset=end
    }
    if(this.digest!==prefix)throw new SourceError('文件前缀不一致，请重新选择原文件')
    return this.digest
  }

  async prepare(file:File,length:number,signal:AbortSignal) {
    if(!this.pending)
      this.pending=await this.run<Segment>({op:'prepare',file,offset:this.offset,length},signal)
    return this.pending
  }

  close() {this.worker.terminate();this.pending=undefined}
}
