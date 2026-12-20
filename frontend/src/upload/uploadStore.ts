// This is the complete persistence schema. Never include credentials, File or worker state.
export interface RecordData {
  owner:string
  key:string
  requestId:string
  directory:string
  fileName:string
  size:number
  modified?:number
  confirmed:boolean
  uploadId?:string
  offset:number
  prefix?:string
  expires?:number
  sha256?:string
}

const table='tasks'
async function transact<T>(mode:IDBTransactionMode,execute:(store:IDBObjectStore)=>IDBRequest<T>) {
  const db=await new Promise<IDBDatabase>((resolve,reject)=>{
    const open=indexedDB.open('netdisk-uploads',1)
    open.onupgradeneeded=()=>{
      const store=open.result.createObjectStore(table,{keyPath:['owner','key']})
      store.createIndex('owner','owner')
    }
    open.onerror=()=>reject(open.error)
    open.onsuccess=()=>resolve(open.result)
  })
  try{
    return await new Promise<T>((resolve,reject)=>{
      const tx=db.transaction(table,mode)
      const request=execute(tx.objectStore(table))
      tx.oncomplete=()=>resolve(request.result)
      tx.onabort=()=>reject(tx.error)
    })
  }finally{db.close()}
}
export const restore=(owner:string):Promise<RecordData[]>=>transact('readonly',s=>s.index('owner').getAll(owner))
export const save=(record:RecordData)=>transact('readwrite',s=>s.put({...record}))
export const remove=(record:RecordData)=>transact('readwrite',s=>s.delete([record.owner,record.key]))
