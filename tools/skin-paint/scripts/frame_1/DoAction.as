stop();
// This clip is loaded into a child of RaceSexPanelsInstance by SKSE.
var menu = this._parent;
if (menu.colorField == undefined) {
    menu = _root.RaceSexMenuBaseInstance.RaceSexPanelsInstance;
}
var f = menu.colorField;
if (f != undefined && menu.pmBridge != undefined && f.pmRows == undefined) {
    var p = f.createEmptyMovieClip("pmRows", f.getNextHighestDepth());
    p._visible = false;
    p._y = 105;
    p.active = false;
    p.drag = -1;
    p.field = f;
    p.menu = menu;
    p.rect = function(c,x,y,w,h,col,alpha) {
        c.beginFill(col,alpha);
        c.moveTo(x,y);
        c.lineTo(x+w,y);
        c.lineTo(x+w,y+h);
        c.lineTo(x,y+h);
        c.lineTo(x,y);
        c.endFill();
    };
    p.text = function(c,n,x,y,w,align,t) {
        c.createTextField(n,c.getNextHighestDepth(),x,y,w,24);
        var tx = c[n];
        tx.selectable = false;
        tx.multiline = false;
        tx.textColor = 16777215;
        tx.embedFonts = true;
        tx.textAutoSize = "shrink";
        var fmt = new TextFormat();
        fmt.font = "$EverywhereMediumFont";
        fmt.size = 18;
        fmt.align = align;
        fmt.color = 16777215;
        tx.setNewTextFormat(fmt);
        tx.text = t;
        tx.setTextFormat(fmt);
    };
    p.rect(p,-154,0,308,98,0,84);
    p.rect(p,-154,0,308,1,10921638,80);
    p.rect(p,-154,97,308,1,10921638,80);
    p.rect(p,-154,0,1,98,10921638,80);
    p.rect(p,153,0,1,98,10921638,80);
    p.make = function(i,label) {
        var row = this.createEmptyMovieClip("row"+i,this.getNextHighestDepth());
        row._y = 6 + i*30;
        row.idx = i;
        this.text(row,"title",-143,0,90,"left",label);
        this.text(row,"num",94,0,48,"right","0.00");
        var hit = row.createEmptyMovieClip("hit",row.getNextHighestDepth());
        hit._x = -47;
        hit._y = 0;
        hit.tabEnabled = false;
        this.rect(hit,-4,0,146,24,0,1);
        this.rect(hit,-1,3,140,18,11184810,90);
        var j = 0; while (j<69) {
            var v = Math.round(255*j/68);
            this.rect(hit,2*j,4,2.05,16,65793*v,100); j = j + 1;
        }
        var thumb = hit.createEmptyMovieClip("thumb",hit.getNextHighestDepth());
        this.rect(thumb,-2.5,2,5,20,0,100);
        this.rect(thumb,-1.5,3,3,18,16777215,100);
        hit.onPress = function() {
            var a = this._parent._parent;
            a.drag = this._parent.idx;
            a.select(a.drag);
            a.readMouse();
        };
        hit.onRelease = hit.onReleaseOutside = function() {
            var a = this._parent._parent;
            if (a.drag >= 0) a.readMouse();
            a.drag = -1;
        };
    };
    p.make(0,menu.pmRoughness);
    p.make(1,menu.pmMetallic);
    var reset = p.createEmptyMovieClip("resetButton",p.getNextHighestDepth());
    reset._y = 66;
    reset.tabEnabled = false;
    p.rect(reset,-141,0,282,24,16777215,10);
    p.text(reset,"title",-136,0,272,"center",menu.pmReset);
    reset.onPress = function() {
        this._parent.resetMaterial();
    };
    p.resetMaterial = function() {
        if (!this.active) return;
        this.drag = -1;
        this.removing = true;
        this.values = [50,0];
        this.menu.pmBridge("resetMaterial");
        this.select(2);
    };
    p.paint = function() {
        var i = 0; while (i<2) {
            var row = this["row"+i];
            var val = this.values[i];
            row.hit.thumb._x = 138*val/100;
            var digits = String(val+100);
            row.num.text = Math.floor(val/100)+"."+digits.substr(1,2);
            if (this.removing) row.num.text = "--";
            row.hit._alpha = this.removing ? 45 : 100;
            row.title.textColor = this.sel == i ? 16777215 : 13421772; i = i + 1;
        }
        this.resetButton.title.textColor = this.removing || this.sel == 2 ? 16777215 : 13421772;
        this.marker._visible = this.sel >= 0;
        this.marker._y = 18+30*this.sel;
    };
    var mk = p.createEmptyMovieClip("marker",p.getNextHighestDepth());
    mk._x = -148;
    mk.beginFill(16777215,100);
    mk.moveTo(0,-4);
    mk.lineTo(3,0);
    mk.lineTo(0,4);
    mk.lineTo(-3,0);
    mk.lineTo(0,-4);
    mk.endFill();
    p.select = function(i) {
        this.sel = i;
        this.field.currentSelectionLeft._visible = i < 0;
        this.field.currentSelectionRight._visible = i < 0;
        this.paint();
    };
    p.set = function(i,v) {
        if (!this.active) return;
        v = Math.max(0,Math.min(100,Math.round(v)));
        if (v == this.values[i] && !this.removing) return;
        this.removing = false;
        this.values[i] = v;
        this.paint();
        this.menu.pmBridge("preview",this.values[0],this.values[1]);
    };
    p.readMouse = function() {
        if (this.drag >= 0) this.set(this.drag,this["row"+this.drag].hit._xmouse*100/138);
    };
    // Keep the retry timer outside the hidden material panel. Scaleform can
    // skip frame events on invisible clips while the mapping is pending.
    var timer = f.createEmptyMovieClip("pmTimer",f.getNextHighestDepth());
    timer.onEnterFrame = function() {
        this._parent.pmRows.tick();
    };
    p.sameEntry = function() {
        return this.field.entry == this.entry &&
            Number(this.entry.tintType) == this.type && this.indexFor(this.entry,this.type) == this.index;
    };
    p.tick = function() {
        if (this.active && this.drag >= 0) this.readMouse();
        if (this.waiting == undefined && !this.active) return;
        this.frames = this.frames + 1;
        if (this.frames < 6) return;
        this.frames = 0;
        if (!this.field._visible || !this.sameEntry()) {
            this.finish(false);
            return;
        }
        if (this.active) {
            if (!this.isTint || this.menu.pmBridge("editing") == 1) return;
            this.finish(false);
        } else if (this.waiting > 0) {
            this.waiting = this.waiting - 1;
            this.begin();
        } else {
            this.waiting = undefined;
        }
    };
    p.open = function() {
        if (this.active) return;
        this.frames = 0;
        this.entry = this.field.entry;
        if (this.entry == undefined || this.entry.tintType == undefined) return;
        this.type = Number(this.entry.tintType);
        this.index = this.indexFor(this.entry,this.type);
        if (this.type == 128 || this.type < 0 || this.index < 0) return;
        this.waiting = 60;
        this.begin();
    };
    p.indexFor = function(entry,type) {
        if (entry.tintIndex != undefined) return Number(entry.tintIndex);
        if (type >= 256) return -1;
        if (type == 7 || type == 14) {
            var id = type == 7 ? 7 : 4;
            var list = this.menu.itemList.entryList;
            var k = 0; while (k<list.length) {
                var slider = list[k]; k = k + 1;
                if (slider.sliderID == id) return Number(slider.position);
            }
            return -1;
        }
        return 0;
    };
    p.begin = function() {
        if (!this.sameEntry()) {
            this.waiting = undefined;
            return;
        }
        var packed = this.menu.pmBridge("begin",this.type,this.index);
        if (packed == -2) return;
        this.waiting = undefined;
        if (packed == undefined || packed < 0) return;
        this.isTint = this.type <= 14;
        this.removing = false;
        this.values = [Math.floor(packed/101),packed%101];
        this.active = true;
        this.drag = -1;
        this.baseY = this.field._y;
        this.btnY = this.field.buttonPanel._y;
        this.saveY = this.field.presetPanel._y;
        this.field._y = this.baseY-51;
        this.field.buttonPanel._y = this.btnY+113;
        this.field.presetPanel._y = this.saveY+113;
        this._visible = true;
        this.select(-1);
    };
    p.finish = function(apply) {
        if (apply && this.active && !this.sameEntry()) apply = false;
        this.waiting = undefined;
        this.entry = undefined;
        if (!this.active) return;
        if (apply && this.drag >= 0) this.readMouse();
        this.drag = -1;
        this.active = false;
        this._visible = false;
        this.field.currentSelectionLeft._visible = true;
        this.field.currentSelectionRight._visible = true;
        this.field._y = this.baseY;
        this.field.buttonPanel._y = this.btnY;
        this.field.presetPanel._y = this.saveY;
        this.menu.pmBridge(apply ? "accept" : "cancel");
    };
    f.pmAccept = f.onAccept;
    f.pmCancel = f.onCancel;
    f.pmInput = f.handleInput;
    f.onAccept = function(e) {
        this.pmRows.finish(true);
        this.pmAccept(e);
    };
    f.onCancel = function(e) {
        this.pmRows.finish(false);
        this.pmCancel(e);
    };
    f.handleInput = function(d,path) {
        var a = this.pmRows;
        var key = d.navEquivalent;
        var pressed = d.value == "keyDown" || d.value == "keyHold";
        if (a.active && pressed) {
            var i = a.sel;
            if (key == "up" || key == "down") {
                var n = this._sliderCount;
                var pos = i < 0 ? this._currentSlider : n+i;
                pos = (pos+n+3+(key == "up" ? -1 : 1))%(n+3);
                if (pos < n) {
                    this._currentSlider = pos;
                    this.UpdateSelection();
                    a.select(-1);
                } else {
                    a.select(pos-n);
                }
                return true;
            }
            if (i == 2) {
                if (key == "left" || key == "right" || key == "home" || key == "gamepad_L1") {
                    a.resetMaterial();
                    return true;
                }
                return this.pmInput(d,path);
            }
            if (i >= 0) {
                var v = a.values[i];
                if (key == "left") v = v-1;
                else if (key == "right") v = v+1;
                else if (key == "home" || key == "gamepad_L1") v = 0;
                else if (key == "end" || key == "gamepad_R1") v = 100;
                else if (key == "gamepad_L2") v = v-10;
                else if (key == "gamepad_R2") v = v+10;
                else return this.pmInput(d,path);
                a.set(i,v);
                return true;
            }
        }
        return this.pmInput(d,path);
    };
    menu.pmShow = menu.ShowColorField;
    menu.ShowColorField = function(show,args) {
        this.colorField.pmRows.finish(false);
        this.pmShow(show,args);
        if (show) this.colorField.pmRows.open();
    };
    menu.pmBridge("ready");
    // Observe actual CharGen operations, never ReadPreset (file list preview).
    var cg = _global.skse.plugins.CharGen;
    if (cg.SavePreset != undefined && cg.LoadPreset != undefined) {
        cg.pmOwner = menu;
        if (cg.pmSaveOriginal == undefined) {
            cg.pmSaveOriginal = cg.SavePreset;
            cg.pmLoadOriginal = cg.LoadPreset;
            cg.SavePreset = function(path,json) {
                if (!json || path.substring(path.length-6,path.length).toLowerCase() != ".jslot")
                    return this.pmSaveOriginal(path,json);
                var owner = this.pmOwner;
                var staging = owner.pmBridge("prepareSave",path);
                if (typeof(staging) != "string") return true;
                if (this.pmSaveOriginal(staging,json)) {
                    owner.pmBridge("abortPreset");
                    return true;
                }
                var count = owner.pmBridge("finishPreset");
                return count == undefined || count < 0;
            };
            cg.LoadPreset = function(path,data,json) {
                var owner = this.pmOwner;
                var managed = json && path.substring(path.length-6,path.length).toLowerCase() == ".jslot";
                if (managed && typeof(owner.pmBridge("prepareLoad",path)) != "string") return true;
                var failed = this.pmLoadOriginal(path,data,json);
                if (managed) {
                    if (failed) {
                        owner.pmBridge("abortPreset");
                        return true;
                    }
                    var count = owner.pmBridge("finishPreset");
                    return count == undefined || count < 0;
                }
                if (!failed && !json && path.substring(path.length-5,path.length).toLowerCase() == ".slot") {
                    var cleared = owner.pmBridge("clearPreset");
                    if (cleared == undefined || cleared < 0) return true;
                }
                return failed;
            };
        }
    }
    if (f._visible && f.enabled) p.open();
}
