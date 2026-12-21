const vm=require('vm'),fs=require('fs'),assert=require('assert/strict');
class Clip{
 constructor(p){this._parent=p;this._visible=true;this.depth=0;this.draws=[];}
 createEmptyMovieClip(n){return this[n]=new Clip(this)}
 getNextHighestDepth(){return ++this.depth}
 createTextField(n){this[n]={setTextFormat(){},setNewTextFormat(){}}}
 beginFill(c,a){this.draws.push(c)}
 endFill(){}moveTo(){}lineTo(){}
}
for (let file of [__dirname+'/scripts/frame_1/DoAction.as',...process.argv.slice(2)]){
 const f=Object.assign(new Clip(),{_y:372.45,_visible:false,buttonPanel:{_y:96},presetPanel:{_y:124},currentSelectionLeft:{},currentSelectionRight:{},_sliderCount:4,UpdateSelection(){},onAccept(){m.ShowColorField(false);},onCancel(){m.ShowColorField(false);},handleInput(){return 'native'}});
 let saved={},log=[],id,temp,mapping=true,editing=true;
 const m={pmRoughness:"Test R",pmMetallic:"Test M",pmReset:"Reset Material",colorField:f,itemList:{entryList:[{sliderID:7,position:9}]},ShowColorField(open,args){f._visible=open;f._currentSlider=0;if(open)f.entry=args.entry},pmBridge(op,x,y){
 log.push(op);if(op==='clearPreset')return bridgeResult;if(op==='editing')return Number(editing);
 if(op==='resetMaterial')temp=-1;
 if(op==='begin'){if(!mapping)return -2;editing=true;id=x+'-'+y;temp=null;return saved[id]??5050}
 if(op==='preview')temp=101*x+y;if(op==='accept'&&temp!=null){if(temp===-1)delete saved[id];else saved[id]=temp;}
 }};
 let bridgeResult=0,fail=false,ops=[],paths=[];
 const cg={
  SavePreset(path,json){assert.equal(this,cg);ops.push(['save',path,json]);return fail},
  LoadPreset(path,data,json){assert.equal(this,cg);data.marker=42;ops.push(['load',path,json]);return fail},
  ReadPreset(){ops.push(['preview']);return false}
 };
 const original=m.pmBridge;
 let canOpen=true;
 m.pmBridge=function(op,path,y){
   if(op==='prepareSave'||op==='prepareLoad'){
     paths.push([op,path]);
     if(!canOpen)return -1;
     return op==='prepareSave'?'private.jslot':path;
   }
   if(op==='finishPreset'||op==='abortPreset'){paths.push([op]);return bridgeResult}
   return original(op,path,y);
 };
 const host={_parent:m,stop(){},TextFormat:function(){},_global:{skse:{plugins:{CharGen:cg}}}};
 vm.runInNewContext(fs.readFileSync(file,'utf8'),host,{timeout:1500});
 assert.equal(log[0],'ready');

 const path='Data/SKSE/Plugins/CharGen/Presets/test/a 你好.JSLOT',data={};
 cg.ReadPreset(path,{},true);
 fail=true;assert.equal(cg.SavePreset(path,true),true);assert.equal(cg.LoadPreset(path,{},true),true);
 assert.equal(cg.LoadPreset('a.slot',{},false),true);
 assert.deepEqual(log,['ready']);
 assert.deepEqual(paths,[['prepareSave',path],['abortPreset'],['prepareLoad',path],['abortPreset']]);
 paths.length=0;
 fail=false;assert.equal(cg.LoadPreset('a.SLOT',{},false),false);
 assert.deepEqual(log,['ready','clearPreset']);
 cg.SavePreset('a.slot',true);assert.equal(paths.length,0);
 assert.equal(cg.SavePreset(path,true),false);assert.equal(cg.LoadPreset(path,data,true),false);
 assert.equal(data.marker,42);assert.deepEqual(paths,[['prepareSave',path],['finishPreset'],['prepareLoad',path],['finishPreset']]);
 assert.equal(ops.at(-2)[1],'private.jslot');assert.equal(ops.at(-1)[1],path);
 canOpen=false;
 assert.equal(cg.SavePreset(path,true),true);assert.equal(cg.LoadPreset(path,data,true),true);
 canOpen=true;
 assert.equal(ops.length,8);
 for (bridgeResult of [-1,undefined]) {
   assert.equal(cg.SavePreset(path,true),true);
   const loaded={};
   assert.equal(cg.LoadPreset(path,loaded,true),false);
   assert.equal(loaded.marker,42);assert.deepEqual(paths.at(-1),['finishPreset']);
   assert.equal(cg.LoadPreset('a.slot',{},false),false);
   assert.equal(log.at(-1),'clearPreset');
 }
 bridgeResult=3;
 assert.equal(cg.SavePreset(path,true),false);
 assert.equal(cg.LoadPreset(path,data,true),false);
 assert.equal(f.pmRows.row0.title.text,'Test R');
 assert.equal(f.pmRows.row1.title.text,'Test M');
 const p=f.pmRows,key=navEquivalent=>f.handleInput({navEquivalent,value:'keyDown'});
 assert.equal(p.row0.hit.draws.length,71);
 for(let t of [7,256,257,258,259]){
 m.ShowColorField(true,{entry:{tintType:t,tintIndex:2}});
 assert.equal(id,t+'-2');assert.equal(p.row0.num.text,'0.50');assert.equal(p.row1.num.text,'0.00');
 assert.equal(p._y,105);assert.equal(f.buttonPanel._y,209);assert.equal(f.presetPanel._y,237);assert.equal(f.buttonPanel._y-p._y-98,6);
 assert.equal(key('right'),'native');
 for(let i=0;i<4;i++)key('down');key('right');assert.equal(p.row0.num.text,'0.51');
 key('down');key('end');assert.equal(p.row1.num.text,'1.00');key('down');assert.equal(p.sel,2);key('down');assert.equal(f._currentSlider,0);
 let hit=p.row0.hit;hit._xmouse=34.5;hit.onPress();assert.equal(p.row0.num.text,'0.25');hit._xmouse=13.8;f.pmTimer.onEnterFrame();hit.onReleaseOutside();
 assert.equal(p.row0.num.text,'0.10');f.onAccept();assert.equal(saved[id],1110);
 assert.equal(f._y,372.45);assert.equal(f.buttonPanel._y,96);assert.equal(f.presetPanel._y,124);
 m.ShowColorField(true,{entry:{tintType:t,tintIndex:2}});key('up');key('up');key('home');assert.equal(p.row1.num.text,'0.00');f.onCancel();
 assert.equal(saved[id],1110);assert.equal(p._visible,false);
 m.ShowColorField(true,{entry:{tintType:t,tintIndex:2}});
 assert.equal(p.resetButton.title.text,'Reset Material');
 p.resetButton.onPress();assert.equal(p.row0.num.text,'--');f.onCancel();assert.equal(saved[id],1110);
 m.ShowColorField(true,{entry:{tintType:t,tintIndex:2}});
 key('up');key('right');f.onAccept();assert.equal(saved[id],undefined);
 }
 m.ShowColorField(true,{entry:{tintType:128}});assert.equal(p.active,false);f.onCancel();
 m.ShowColorField(true,{entry:{tintType:7}});assert.equal(id,'7-9');
 for(let i=0;i<=100;i++){p.set(1,i);assert.equal(p.row1.num.text,(i/100).toFixed(2));}
 m.ShowColorField(false);assert.equal(log.at(-1),'cancel');
 mapping=false;
 m.ShowColorField(true,{entry:{tintType:7,tintIndex:4}});
 const tick=n=>{for(let i=0;i<n;i++)f.pmTimer.onEnterFrame()};
 tick(120);assert.equal(p.active,false);mapping=true;tick(6);
 assert.equal(p.active,true);assert.equal(id,'7-4');
 editing=false;tick(6);assert.equal(p.active,false);assert.equal(editing,false);f.onCancel();
 // RaceMenu can reuse the same entry object between the final tick and Accept.
 for(const t of [7,256,257,258,259]){
   const entry={tintType:t,tintIndex:8};
   m.ShowColorField(true,{entry});
   const hit=p.row1.hit;
   hit._xmouse=138;hit.onPress();entry.tintIndex=9;f.onAccept();
   assert.equal(log.at(-1),'cancel');assert.equal(saved[t+'-8'],undefined);
   m.ShowColorField(true,{entry});key('up');key('right');entry.tintType=2;
   tick(6);assert.equal(p.active,false);assert.equal(log.at(-1),'cancel');f.onCancel();
 }
 m.ShowColorField(true,{entry:{tintType:258}});assert.equal(p.active,false);f.onCancel();
 m.ShowColorField(true,{entry:{tintType:7}});p.set(0,17);
 m.itemList.entryList[0].position=3;f.onAccept();assert.equal(log.at(-1),'cancel');
 m.itemList.entryList=[];m.ShowColorField(true,{entry:{tintType:7}});assert.equal(p.active,false);f.onCancel();
 m.ShowColorField(true,{entry:{tintType:1}});assert.equal(id,'1-0');f.onCancel();
 m.ShowColorField(true,{entry:{tintType:258,tintIndex:0}});
 for(const [navEquivalent,value] of [['up','keyDown'],['up','keyDown'],['right','keyHold'],['gamepad_R2','keyDown']])
   assert.equal(f.handleInput({navEquivalent,value}),true);
 assert.equal(p.row1.num.text,'0.11');f.onCancel();
 mapping=false;m.ShowColorField(true,{entry:{tintType:7,tintIndex:5}});
 f.onCancel();mapping=true;tick(120);assert.equal(p.active,false);
 mapping=false;m.ShowColorField(true,{entry:{tintType:7,tintIndex:6}});
 tick(400);mapping=true;tick(6);assert.equal(p.active,false);f.onCancel();
 console.log('PASS',file,'5 layer types, navigation, drag, accept, cancel, every displayed value');
}
