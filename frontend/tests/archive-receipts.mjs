import assert from 'node:assert/strict'
import {openBrowser} from './edge.mjs'

const [origin,host,id,receipt,doubt]=process.argv.slice(2)
const {browser,close}=await openBrowser()
try{
  const page=await browser.newPage({ignoreHTTPSErrors:true,hasTouch:true,viewport:{width:390,height:844}})
  page.setDefaultTimeout(15000)
  const errors=[],posts=[]
  page.on('pageerror',e=>errors.push(e.name))
  page.on('request',req=>{
    if(req.method()==='POST'&&req.url().endsWith('/service/transfer/verify'))posts.push(req.postDataJSON())
  })
  await page.goto(origin+'/user/login')
  await page.getByLabel('用户名').fill('user')
  await page.getByLabel('密码').fill(process.env.NETDISK_TEST_PASSWORD)
  await Promise.all([page.waitForURL('**/user/files'),page.getByRole('button',{name:'登录'}).click()])
  await page.goto(origin+'/user/transferTasks')
  const interrupted=page.getByRole('article',{name:'批量上传 '+doubt})
  await interrupted.locator('summary').tap()
  await interrupted.getByText('接收端发布结果不明',{exact:true}).waitFor()
  assert(await interrupted.getByRole('button',{name:'再次核实'}).isVisible())
  await interrupted.locator('summary').tap()
  const card=page.getByRole('article',{name:'批量上传 '+id})
  if(process.env.NETDISK_RESTORED){
    await page.getByText(/重启后仍可查询记录/).waitFor()
    await card.getByText(/重启后恢复的记录/).waitFor()
  }
  await card.getByText('结果待核实',{exact:true}).waitFor()
  await card.locator('summary').tap()
  await card.getByText(receipt,{exact:true}).waitFor()
  await card.getByLabel('目标网盘').fill(host)
  await card.getByLabel('目标用户名').fill('user')
  await card.getByLabel('目标密码').fill(process.env.NETDISK_PEER_PASSWORD)
  await card.getByRole('button',{name:'核实回执'}).tap()
  await card.getByText('接收端查询核实',{exact:true}).waitFor()
  assert.equal(posts.length,1)
  assert.equal(posts[0].taskId,id)
  assert.equal(posts[0].receiptId,receipt)
  assert(!Object.hasOwn(posts[0],'password'))
  assert.equal(await card.getByLabel('目标密码').count(),0)
  const stored=await page.evaluate(()=>JSON.stringify([localStorage,sessionStorage]))
  assert(!stored.includes(process.env.NETDISK_PEER_PASSWORD)&&!stored.includes('refreshed'))
  assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth))
  await page.reload()
  await card.getByText('已完成',{exact:true}).waitFor()
  assert.deepEqual(errors,[])
  console.log('PASS mobile receipt verification, no stored peer credentials and refreshed status')
}finally{await close()}
