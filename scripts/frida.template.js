function GetOptions(){
    const opts = new BlutterOpts();
    opts.IgnoreByClassFuncRegex(/(anim|battery|anon_|build|widget|Dependencies|Observer|Render)/i);
    //opts.SpyByClassFuncRegex(/interestingclass.+::func_prefix.+/,4);
    // opts.SpyByFunctionAddy(0x2fd950, "ImportantFunc",10);
    return opts;
}
const ShowNullField = false;
const MaxDepth = 5;
const WriteFuncNameBeforeTrace = true; //useful if it may crash to know what caused it
var libapp = null;

class BlutterOpts {
    
    ignoreRegexes = [];
    spyRegexes = [];
    SpyFunctions = [];
    spyCount = 0;
    
    //similar to SpyByClassFuncRegex except any regex matches here will explicitly not be spied on.  Good to be able to cast a wide net and then exclude things you don't care about or that cause crashes.
    IgnoreByClassFuncRegex(regex){
        this.ignoreRegexes.push(new SpyRegex(regex));
    }
    // Spys on a function by matching the provided js regex against the ida formatted class/function name that is in the format similar to: my_lib$bean$pathwith_bean_ClassINfoBean::get_someval_311eb0_check
    SpyByClassFuncRegex(regex,maxDepth=MaxDepth){
        this.spyRegexes.push(new SpyRegex(regex,maxDepth));
    }
    // takes an address in the form of 0x2fd950 for example, you can find a list of functions and their addresses in the generated ida_script/addNames.py file, you can optionally pass a display name to show when entered
    SpyByFunctionAddy(address, name="", maxDepth=MaxDepth){
        this.SpyFunctions.push(new SpyFunc(address,name,maxDepth));
    }
    SetSpys(){
        if (this.spyRegexes.length > 0){
            const FuncPtrToName = GetFuncPtrMap();
            for( const [fnptr, fnname] of FuncPtrToName.entries()) {
                let wasMatch=false;
                let maxDepth=-1;
                for (const spy of this.spyRegexes) {
                    if (spy.regex.test(fnname)){
                        wasMatch=true;
                        if (spy.maxDepth > maxDepth)
                            maxDepth = spy.maxDepth;
                    }
                }
                if (wasMatch){
                    for (const spy of this.ignoreRegexes)
                        if (spy.regex.test(fnname))
                            wasMatch=false;
                }
                if (wasMatch)
                    this.SpyByFunctionAddy(fnptr,fnname,maxDepth);
                
            }
        }
        for (const spy of this.SpyFunctions)
            this._SetSpy(spy);
    }
    _SetSpy(spy){
        const fullName = spy.name;
        const maxDepth = spy.maxDepth;
        Interceptor.attach(libapp.add(spy.address), {
            onEnter: function () {
                if (WriteFuncNameBeforeTrace && fullName)
                    console.log(`${fullName}..`);
                init(this.context);
                console.log(fullName, JSON.stringify(getArguments(this.context, spy.address, maxDepth), nonFiniteNumberAsText, 2));
            }
        });
        console.log(`Blutter Intercept #${++this.spyCount}: ${fullName} (${spy.address})`);
    }
}
class SpyRegex {
    constructor(regex, maxDepth = MaxDepth){
        this.maxDepth = maxDepth;
        this.regex = regex;
    }
}
class SpyFunc {
    constructor(address,name="",maxDepth=MaxDepth){
        this.address = address;
        this.name = name;
        this.maxDepth = maxDepth;
    }
}

function onLibappLoaded() {
    const opts = GetOptions();
    opts.SetSpys();
    
}
function tryLoadLibapp() {
    try {
        libapp = Module.findBaseAddress('libapp.so');
    } catch (e) {
        if (e instanceof TypeError && e.message === "not a function") {
            libapp = Process.findModuleByName('libapp.so');
            if (libapp != null) {
                libapp = libapp.base;
            }
        } else {
            throw e;
        }
    }
    if (libapp === null)
        setTimeout(tryLoadLibapp, 500);    
    else
        onLibappLoaded();
}
tryLoadLibapp();

const PointerCompressedEnabled = true;
const CompressedWordSize = 4;
const HeapAddressReg = 'x28';
const NullReg = 'x22';
const StackReg = 'x15';

if (!PointerCompressedEnabled)
    console.error("now support only compressed pointer");

let HeapAddress = 0;
// this function must be called at least on first interception of Dart function
function init(context) {
    if (HeapAddress === 0) {
        // heap bit register value is not shifted
        HeapAddress = context[HeapAddressReg].shl(32);
    }
}

function getDartBool(ptr, cls) {
    return ptr.add(cls.valOffset).readU8() != 0;
}

// JSON has no BigInt, and a number can't hold every int of more than 53 bits.
function numberOrText(bigInt) {
    return Number.isSafeInteger(Number(bigInt)) ? Number(bigInt) : `${bigInt}`;
}

function getInt64(ptr) {
    return numberOrText(BigInt(ptr.readS64().toString()));
}

function getDartMint(ptr, cls) {
    return getInt64(ptr.add(cls.valOffset));
}

function getDartDouble(ptr, cls) {
    return ptr.add(cls.valOffset).readDouble();
}

function getDartString(ptr, cls) {
    const len = ptr.add(cls.lenOffset).readU32() >> 1; // Dart store string length as Smi
    return ptr.add(cls.dataOffset).readUtf8String(len);
}

function getDartTwoByteString(ptr, cls) {
    const len = ptr.add(cls.lenOffset).readU32() >> 1; // Dart store string length as Smi
    return ptr.add(cls.dataOffset).readUtf16String(len);
}

function hasSimpleValue(cls) {
    return [CidNull, CidSmi, CidMint, CidDouble, CidBool, CidString, CidTwoByteString].includes(cls.id);
}

function getDartArray(ptr, cls, depthLeft, glen = null) {
    // TODO: type arguments
    // Dart store array length as Smi
    const len = glen === null ? ptr.add(cls.lenOffset).readU32() >> 1 : glen;
    let vals = [];
    let dataPtr = ptr.add(cls.dataOffset);
    for (let i = 0; i < len; i++) {
        let dptr = dataPtr.add(i * CompressedWordSize).readPointer();
        const [tptr, ocls, fieldValue] = getTaggedObjectValue(dptr, depthLeft - 1);
        if (hasSimpleValue(ocls)) {
            vals.push(fieldValue);
        }
        else {
            const key = `${ocls.name}@${tptr.toString().slice(2)}`;
            vals.push({[key]: fieldValue});
        }
    }
    return vals;
}

function getDataArray(ptr, cls) {
    return decompressPointer(ptr.add(cls.dataOffset).readPointer()).sub(1);
}

function getDartGrowableArray(ptr, cls, depthLeft) {
    // TODO: type arguments
    const len = ptr.add(cls.lenOffset).readU32() >> 1; // Dart store array length as Smi
    return getDartArray(getDataArray(ptr, cls), Classes[CidArray], depthLeft, len);
}

function getDartTypedArrayValues(ptr, cls, elementSize, readValFn) {
    const len = ptr.add(cls.lenOffset).readU32() >> 1;
    let dataPtr = ptr.add(cls.dataOffset);
    let vals = [];
    for (let i = 0; i < len; i++) {
        let val = readValFn(dataPtr.add(i * elementSize));
        vals.push(val);
    }
    return vals;
}

let funcPtrMap = null;

function getDartClosure(ptr, cls) {
    let ep = ptr.add(cls.epOffset).readPointer();
    let fnName = 'unknown';
    if (libapp !== null) {
        if (funcPtrMap === null)
            funcPtrMap = GetFuncPtrMap();
        let offset = ep.sub(libapp).toInt32();
        fnName = funcPtrMap.get(offset) || ('fn_' + offset.toString(16));
    }
    return `Closure(${fnName})`;
}

function getDartLinkedHashData(ptr, cls, depthLeft, isMap) {
    const usedData = ptr.add(cls.usedOffset).readU32() >> 1;
    let arrPtr = getDataArray(ptr, cls);
    let dataCls = Classes[CidArray];
    // Dart overwrites a deleted key or set element with a pointer to the array itself.
    const isDeleted = keyPtr => decompressPointer(keyPtr).sub(1).equals(arrPtr);

    if (isMap) {
        let result = {};
        for (let i = 0; i < usedData; i += 2) {
            let keyPtr = arrPtr.add(dataCls.dataOffset + i * CompressedWordSize).readPointer();
            if (isDeleted(keyPtr)) continue;
            let valPtr = arrPtr.add(dataCls.dataOffset + (i + 1) * CompressedWordSize).readPointer();
            const [kTptr, kCls, kVal] = getTaggedObjectValue(keyPtr, depthLeft - 1);
            const [vTptr, vCls, vVal] = getTaggedObjectValue(valPtr, depthLeft - 1);
            let keyStr = hasSimpleValue(kCls) ? kVal : `${kCls.name}@${kTptr.toString().slice(2)}`;
            result[keyStr] = vVal;
        }
        return result;
    } else {
        let items = [];
        for (let i = 0; i < usedData; i++) {
            let valPtr = arrPtr.add(dataCls.dataOffset + i * CompressedWordSize).readPointer();
            if (isDeleted(valPtr)) continue;
            const [vTptr, vCls, vVal] = getTaggedObjectValue(valPtr, depthLeft - 1);
            items.push(vVal);
        }
        return items;
    }
}

function getDartMap(ptr, cls, depthLeft) {
    return getDartLinkedHashData(ptr, cls, depthLeft, true);
}

function getDartSet(ptr, cls, depthLeft) {
    return getDartLinkedHashData(ptr, cls, depthLeft, false);
}

function isFieldNative(fieldBitmap, offset) {
    const idx = offset / CompressedWordSize;
    return (fieldBitmap & (1 << idx)) !== 0;
}

// tptr (tagged pointer) is only for tagged object (HeapBit in address except Smi)
// return format: value
function getObjectValue(ptr, cls, depthLeft = MaxDepth) {
    if (depthLeft <= 0 && [CidArray, CidImmutableArray, CidGrowableArray, CidSet, CidConstSet, CidMap, CidConstMap].includes(cls.id)) {
        return 'no more recursive';
    }

    switch (cls.id) {
    case CidObject:
        console.error(`Object cid should not reach here`);
        return;
    case CidNull:
        return null;
    case CidBool:
        return getDartBool(ptr, cls);
    case CidString:
        return getDartString(ptr, cls);
    case CidTwoByteString:
        return getDartTwoByteString(ptr, cls);
    case CidMint:
        return getDartMint(ptr, cls);
    case CidDouble:
        return getDartDouble(ptr, cls);
    case CidArray:
    case CidImmutableArray:
        return getDartArray(ptr, cls, depthLeft);
    case CidGrowableArray:
        return getDartGrowableArray(ptr, cls, depthLeft);
    case CidUint8Array:
        return getDartTypedArrayValues(ptr, cls, 1, (p) => p.readU8());
    case CidInt8Array:
        return getDartTypedArrayValues(ptr, cls, 1, (p) => p.readS8());
    case CidUint16Array:
        return getDartTypedArrayValues(ptr, cls, 2, (p) => p.readU16());
    case CidInt16Array:
        return getDartTypedArrayValues(ptr, cls, 2, (p) => p.readS16());
    case CidUint32Array:
        return getDartTypedArrayValues(ptr, cls, 4, (p) => p.readU32());
    case CidInt32Array:
        return getDartTypedArrayValues(ptr, cls, 4, (p) => p.readS32());
    case CidUint64Array:
        return getDartTypedArrayValues(ptr, cls, 8, (p) => numberOrText(BigInt(p.readU64().toString())));
    case CidInt64Array:
        return getDartTypedArrayValues(ptr, cls, 8, getInt64);
    case CidClosure:
        return getDartClosure(ptr, cls);
    case CidSet:
    case CidConstSet:
        return getDartSet(ptr, cls, depthLeft);
    case CidMap:
    case CidConstMap:
        return getDartMap(ptr, cls, depthLeft);
    }

    if (cls.id < NumPredefinedCids) {
        const msg = `Unhandle class id: ${cls.id}, ${cls.name}`;
        console.log(msg);
        return msg;
    }
    
    if (depthLeft <= 0) {
        return 'no more recursive';
    }

    // find parent tree
    let parents = [];
    let scls = Classes[cls.sid];
    while (scls.id != CidObject) {
        parents.push(scls);
        scls = Classes[scls.sid];
    }
    // get value from top parent to bottom parent
    let values = {};
    while (parents.length > 0) {
        const sscls = scls;
        scls = parents.pop();
        const parentValue = getInstanceValue(ptr, scls, sscls, depthLeft);
        values[`parent!${scls.name}`] = parentValue;
    }
    const myValue = getInstanceValue(ptr, cls, scls, depthLeft);
    Object.assign(values, myValue);
    return values;
}

function getInstanceValue(ptr, cls, scls, depthLeft = MaxDepth) {
    let values = {};
    let offset = scls.size;
    while (offset < cls.size) {
        if (offset == cls.argOffset) {
            // TODO: type arguments
            offset += CompressedWordSize;
        }
        else if (isFieldNative(cls.fbitmap, offset)) {
            if (PointerCompressedEnabled && !isFieldNative(cls.fbitmap, offset + CompressedWordSize))
                console.error("Native type but use only 4 bytes");
            
            let val = ptr.add(offset).readU64();
            // TODO: this might not work on javascript because all number are floating pointer (except BigInt)
            // it is rare to find integer that larger than 0x1000_0000_0000_0000
            //   while double is very common because of exponent value
            // to know exact type (int or double), we have to check from register type in assembly
            if (val <= 0x1000000000000000n || val >= 0xffffffffffff0000n) {
                // it should be integer
                values[`off_${offset.toString(16)}`] = val;
            }
            else {
                val = ptr.add(offset).readDouble();
                values[`off_${offset.toString(16)}`] = val;
            }
            offset += CompressedWordSize * 2;
        }
        else {
            // object
            let dptr = ptr.add(offset).readPointer();
            const [tptr, ocls, fieldValue] = getTaggedObjectValue(dptr, depthLeft - 1);
            if (ocls.id === CidSmi) {
                values[`off_${offset.toString(16)}!Smi`] = fieldValue;
            }
            else if (ocls.id !== CidNull) {
                values[`off_${offset.toString(16)}!${ocls.name}@${tptr.toString().slice(2)}`] = fieldValue;
            }
            else if (ShowNullField) {
                values[`off_${offset.toString(16)}`] = fieldValue;
            }
            offset += CompressedWordSize;
        }
    }

    return values;
}

// tptr (tagged pointer) is only for tagged object (HeapBit in address except Smi)
// return format: [tptr, cls, values]
function getTaggedObjectValue(tptr, depthLeft = MaxDepth) {
    if (!isHeapObject(tptr)) {
        // smi
        // TODO: below support only compressed pointer (4 bytes)
        return [tptr, Classes[CidSmi], tptr.toInt32() >> 1];
    }

    tptr = decompressPointer(tptr);
    let ptr = tptr.sub(1);
    const cls = Classes[getObjectCid(ptr)];
    const values = getObjectValue(ptr, cls, depthLeft);
    return [tptr, cls, values];
}

// JSON has no infinity or NaN.
function nonFiniteNumberAsText(key, value) {
    return typeof value === 'number' && !Number.isFinite(value) ? `${value}` : value;
}

// Returns the arguments under the names they have in dart/. Those that the function doesn't use can be missing.
function getArguments(context, address, maxDepth) {
    const places = ArgumentPlaces.get(address);
    if (places === undefined)
        return 'unknown arguments';
    const result = {};
    const add = (name, value, getUntaggedValue) => {
        if (!isTagged(value)) {
            result[name] = getUntaggedValue();
            return;
        }
        const [tptr, cls, objectValue] = getTaggedObjectValue(value, maxDepth);
        result[hasSimpleValue(cls) ? name : `${name}!${cls.name}@${tptr.toString().slice(2)}`] = objectValue;
    };
    for (const [name, register, kind] of places.registers) {
        const value = context[register];
        if (register.startsWith('d'))
            result[name] = value;
        else
            add(name, value, () => kind === 'object' ? value.toInt32() >> 1 : getIntOrSmi(value, kind === 'int'));
    }
    const { names, count, stackCount } = places.isDescribed ? getDescribedArguments(context)
        : { names: [], count: places.stackCount, stackCount: places.stackCount };
    for (let i = count - stackCount; i < count; i++) {
        const number = places.implicitName === null ? i : i - 1;
        const isAfterRegisters = !places.isDescribed && places.registers.length !== 0;
        const name = names[i] ?? (isAfterRegisters ? `stackArg${i}` : number < 0 ? places.implicitName : places.names[number] ?? `arg${number}`);
        const slot = context[StackReg].add(8 * (count - 1 - i));
        const value = slot.readPointer();
        add(name, value, () => names[i] !== undefined ? value.toInt32() >> 1 : isProbablyDouble(slot) ? slot.readDouble() : getIntOrSmi(value, false));
    }
    return result;
}

// Whether the value has the upper half that Dart gives pointers to objects.
function isTagged(value) {
    return value.shr(32).equals(HeapAddress.shr(32));
}

function isProbablyDouble(ptr) {
    const number = BigInt(ptr.readS64().toString());
    return number > 0x1000000000000000n || number < -0x1000000000000000n;
}

// An even number of 32 bits is the int itself, or a Smi, which is twice the int.
function getIntOrSmi(value, isInt) {
    const number = BigInt.asIntN(64, BigInt(value.toString()));
    const int = numberOrText(number);
    const canBeSmi = !isInt && number !== 0n && number % 2n === 0n && number >= -0x80000000n && number <= 0xffffffffn;
    return canBeSmi ? `${int} or ${value.toInt32() >> 1}` : int;
}

// Reads the arguments descriptor, which a call passes to a function with optional or type parameters.
function getDescribedArguments(context) {
    const entries = getDartArray(decompressPointer(context.x4).sub(1), Classes[CidArray], 1);
    const [, count, stackCount] = entries;
    const names = [];
    for (let i = 4; entries[i] !== null; i += 2)
        names[entries[i + 1]] = entries[i];
    return { names, stackCount, count };
}

function isHeapObject(ptr) {
    return (ptr.toInt32() & 1) == 1;
}

function getObjectTag(ptr) {
    const tag = ptr.readU64();
    const objSize = ((tag >> 8) & 0xf) * 8;
    const cid = (tag >> ClassIdTagPos) & ClassIdTagMask;
    //const hashId = (tag >> 32) & 0xffffffff;
    return [cid, objSize];
}

function getObjectCid(ptr) {
    const tag = ptr.readU32();
    return (tag >> ClassIdTagPos) & ClassIdTagMask;
}

function decompressPointer(dptr) {
    if (PointerCompressedEnabled) {
        if (HeapAddress === 0)
            console.error("Uninitialized HeapAddress");
        return HeapAddress.add(dptr.toInt32());
    }
    return dptr;
}