/*
 ** filesystem-binding.cpp
 **
 ** This file is part of mkxp.
 **
 ** Copyright (C) 2013 - 2021 Amaryllis Kulla <ancurio@mapleshrine.eu>
 **
 ** mkxp is free software: you can redistribute it and/or modify
 ** it under the terms of the GNU General Public License as published by
 ** the Free Software Foundation, either version 2 of the License, or
 ** (at your option) any later version.
 **
 ** mkxp is distributed in the hope that it will be useful,
 ** but WITHOUT ANY WARRANTY; without even the implied warranty of
 ** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 ** GNU General Public License for more details.
 **
 ** You should have received a copy of the GNU General Public License
 ** along with mkxp.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "src/config.h"

#include "binding-util.h"

#include "filesystem.h"
#ifdef __3DS__
#include "gl3ds.h"
#endif
#include "sharedstate.h"
#include "src/util/util.h"

#if RAPI_FULL > 187
#include "ruby/encoding.h"
#include "ruby/intern.h"
#else
#include "intern.h"
#endif

#if RAPI_MAJOR >= 2
#include <ruby/thread.h>

#ifdef __3DS__
#include <algorithm>
#include <list>
#include <string>
#include <strings.h>
#endif
#endif

static void fileIntFreeInstance(void *inst) {
    SDL_RWops *ops = static_cast<SDL_RWops *>(inst);
    
    SDL_RWclose(ops);
    SDL_FreeRW(ops);
}

#if RAPI_FULL > 187
DEF_TYPE_CUSTOMFREE(FileInt, fileIntFreeInstance);
#else
DEF_ALLOCFUNC_CUSTOMFREE(FileInt, fileIntFreeInstance);
#endif

static VALUE fileIntForPath(const char *path, bool rubyExc) {
    VALUE klass = rb_const_get(rb_cObject, rb_intern("FileInt"));
    
    VALUE obj = rb_obj_alloc(klass);
    
    SDL_RWops *ops = SDL_AllocRW();
    
    try {
        shState->fileSystem().openReadRaw(*ops, path);
    } catch (const Exception &e) {
        SDL_FreeRW(ops);
        
        throw e;
    }
    
    setPrivateData(obj, ops);
    
    return obj;
}

#if RAPI_MAJOR >= 2
typedef struct {
    SDL_RWops *ops;
    void *dst;
    int length;
} fileIntReadCbArgs;

void call_RWread_cb(fileIntReadCbArgs *args) {
    SDL_RWread(args->ops, args->dst, 1, args->length);
}
#endif

RB_METHOD(fileIntRead) {
    
    int length = -1;
    rb_get_args(argc, argv, "|i", &length RB_ARG_END);
    
    SDL_RWops *ops = getPrivateData<SDL_RWops>(self);
    
    if (length == -1) {
        Sint64 cur = SDL_RWtell(ops);
        Sint64 end = SDL_RWseek(ops, 0, SEEK_END);
        
        // Sometimes SDL_RWseek will fail for no reason
        // with encrypted archives, so let's just ask
        // for the size up front
        if (end < 0)
            end = ops->size(ops);
        
        length = end - cur;
        SDL_RWseek(ops, cur, SEEK_SET);
    }
    
    if (length == 0)
        return Qnil;
    
    VALUE data = rb_str_new(0, length);
    
    
    
#if RAPI_MAJOR >= 2
    fileIntReadCbArgs cbargs {ops, RSTRING_PTR(data), length};
    rb_thread_call_without_gvl([](void* args) -> void* {
        call_RWread_cb((fileIntReadCbArgs*)args);
        return 0;
    }, (void*)&cbargs, 0, 0);
#else
    SDL_RWread(ops, RSTRING_PTR(data), 1, length);
#endif
    
    return data;
}

RB_METHOD(fileIntClose) {
    RB_UNUSED_PARAM;
    
    SDL_RWops *ops = getPrivateData<SDL_RWops>(self);
    SDL_RWclose(ops);
    
    return Qnil;
}

RB_METHOD(fileIntGetByte) {
    RB_UNUSED_PARAM;
    
    SDL_RWops *ops = getPrivateData<SDL_RWops>(self);
    
    unsigned char byte;
    size_t result = SDL_RWread(ops, &byte, 1, 1);
    
    return (result == 1) ? rb_fix_new(byte) : Qnil;
}

RB_METHOD(fileIntBinmode) {
    RB_UNUSED_PARAM;
    
    return Qnil;
}

#if RAPI_FULL <= 187
RB_METHOD(fileIntPos) {
    SDL_RWops *ops = getPrivateData<SDL_RWops>(self);
    
    long long pos = SDL_RWtell(ops); // Will return -1 if it doesn't work
    return LL2NUM(pos);
}
#endif

#ifdef __3DS__
/* mkxp-z-3ds: the contents of map files read lately. Essentials loads the map it enters and those around
 * it on every change; from the SD card each takes about 50 ms. Not the objects: games change them. */
struct MapFiles {
    static const size_t MAX_FILE = 256 * 1024, MAX_BYTES = 1024 * 1024;
    struct File { std::string name, data; };
    std::list<File> files; // last used first
    size_t bytes = 0;

    static bool wants(const char *name) { return strncasecmp(name, "Data/Map", 8) == 0; }
    std::list<File>::iterator find(const char *name) {
        return std::find_if(files.begin(), files.end(), [name](const File &f) { return strcasecmp(f.name.c_str(), name) == 0; });
    }
    const std::string *get(const char *name) {
        auto it = find(name);
        if (it == files.end()) return nullptr;
        files.splice(files.begin(), files, it);
        return &it->data;
    }
    void forget(const char *name) {
        auto it = find(name);
        if (it == files.end()) return;
        bytes -= it->data.size();
        files.erase(it);
    }
    void put(const char *name, const char *data, size_t size) {
        if (size > MAX_FILE) return;
        try {
            files.push_front(File{name, std::string(data, size)});
        } catch (const std::bad_alloc &) {
            return;
        }
        bytes += size;
        while (bytes > MAX_BYTES) {
            bytes -= files.back().data.size();
            files.pop_back();
        }
    }
};
static MapFiles mapFiles;

/* A map read on another core: see PortalXPImages.prepare_map */
void keepMapFile(const std::string &name, const std::string &data) {
    if (!mapFiles.get(name.c_str())) mapFiles.put(name.c_str(), data.data(), data.size());
}

/* mkxp-z-3ds: maps already read. Making the objects of a map takes the console longer than reading its file,
 * and a game asks for the same few again and again: the town after every house, its neighbours, and a map
 * only to see which song it has. What the game gets is a copy of the parts that games change: the map, its
 * tiles, the list of events and the events. The pages of the events are shared. */
struct Maps {
    static const long MAX_KEPT = 8, KEPT_IF_TIGHT = 3;
    VALUE kept = Qnil; // [name, map], last used first

    static int copyEvent(VALUE key, VALUE event, VALUE events) {
        rb_hash_aset(events, key, SPECIAL_CONST_P(event) ? event : rb_obj_dup(event));
        return ST_CONTINUE;
    }
    static bool isMap(VALUE map) {
        return RB_TYPE_P(map, RUBY_T_OBJECT) && RB_TYPE_P(rb_attr_get(map, rb_intern("@events")), RUBY_T_HASH) &&
               !NIL_P(rb_attr_get(map, rb_intern("@data")));
    }
    static VALUE copy(VALUE map) {
        VALUE ret = rb_obj_dup(map), events = rb_hash_new();
        rb_hash_foreach(rb_attr_get(map, rb_intern("@events")), copyEvent, events);
        rb_ivar_set(ret, rb_intern("@events"), events);
        rb_ivar_set(ret, rb_intern("@data"), rb_obj_dup(rb_attr_get(map, rb_intern("@data"))));
        return ret;
    }
    VALUE take(const char *name) {
        for (long i = 0; !NIL_P(kept) && i < RARRAY_LEN(kept); i++) {
            VALUE entry = rb_ary_entry(kept, i);
            if (strcasecmp(RSTRING_PTR(rb_ary_entry(entry, 0)), name) == 0) return rb_ary_delete_at(kept, i);
        }
        return Qnil;
    }
    /* A copy of the map, or nil */
    VALUE get(const char *name) {
        VALUE entry = take(name);
        if (NIL_P(entry)) return Qnil;
        rb_ary_unshift(kept, entry);
        return copy(rb_ary_entry(entry, 1));
    }
    /* Keeps a map just read, and returns what to give to the game */
    VALUE put(const char *name, VALUE map) {
        if (!isMap(map)) return map;
        if (NIL_P(kept)) {
            rb_gc_register_address(&kept);
            kept = rb_ary_new();
        }
        take(name);
        rb_ary_unshift(kept, rb_assoc_new(rb_str_new_cstr(name), map));
        const long most = gl3dsHeapFree() < (8u << 20) ? KEPT_IF_TIGHT : MAX_KEPT;
        while (RARRAY_LEN(kept) > most) rb_ary_pop(kept);
        return copy(map);
    }
};
static Maps maps;
#endif

VALUE
kernelLoadDataInt(const char *filename, bool rubyExc, bool raw) {
    //rb_gc_start();
#ifdef __3DS__
    const bool isMap = !raw && MapFiles::wants(filename);
    if (isMap) {
        VALUE map = maps.get(filename);
        if (!NIL_P(map)) return map;
        if (const std::string *kept = mapFiles.get(filename)) {
            VALUE data = rb_str_new(kept->data(), kept->size());
            return maps.put(filename, rb_funcall2(rb_const_get(rb_cObject, rb_intern("Marshal")), rb_intern("load"), 1, &data));
        }
    }
#endif
    
    VALUE port = fileIntForPath(filename, rubyExc);
    VALUE result;
    if (!raw) {
        VALUE marsh = rb_const_get(rb_cObject, rb_intern("Marshal"));
        
        // FIXME need to catch exceptions here with begin rescue
        VALUE data = fileIntRead(0, 0, port);
#ifdef __3DS__
        if (isMap && RB_TYPE_P(data, RUBY_T_STRING)) mapFiles.put(filename, RSTRING_PTR(data), RSTRING_LEN(data));
#endif
        result = rb_funcall2(marsh, rb_intern("load"), 1, &data);
#ifdef __3DS__
        if (isMap) result = maps.put(filename, result);
#endif
    } else {
        result = fileIntRead(0, 0, port);
    }
    
    rb_funcall2(port, rb_intern("close"), 0, NULL);
    
    return result;
}

RB_METHOD_GUARD(kernelLoadData) {
    RB_UNUSED_PARAM;
    
    VALUE filename;
    VALUE raw;
    rb_scan_args(argc, argv, "11", &filename, &raw);
    SafeStringValue(filename);
    
    bool rawv;
    rb_bool_arg(raw, &rawv);
    return kernelLoadDataInt(RSTRING_PTR(filename), true, rawv);
}
RB_METHOD_GUARD_END

RB_METHOD(kernelSaveData) {
    RB_UNUSED_PARAM;
    
    VALUE obj;
    VALUE filename;
    
    rb_get_args(argc, argv, "oS", &obj, &filename RB_ARG_END);
    
#ifdef __3DS__
    mapFiles.forget(StringValueCStr(filename));
    maps.take(StringValueCStr(filename));
#endif
    VALUE file = rb_file_open_str(filename, "wb");
    
    VALUE marsh = rb_const_get(rb_cObject, rb_intern("Marshal"));
    
    VALUE v[] = {obj, file};
    rb_funcall2(marsh, rb_intern("dump"), ARRAY_SIZE(v), v);
    
    rb_io_close(file);
    
    return Qnil;
}
#if RAPI_FULL > 187
#if RAPI_FULL < 270
static VALUE stringForceUTF8(VALUE arg)
#else
static VALUE stringForceUTF8(RB_BLOCK_CALL_FUNC_ARGLIST(arg, callback_arg))
#endif
{
    if (RB_TYPE_P(arg, RUBY_T_STRING) && ENCODING_IS_ASCII8BIT(arg))
        rb_enc_associate_index(arg, rb_utf8_encindex());
    
    return arg;
}

#if RAPI_FULL < 270
static VALUE customProc(VALUE arg, VALUE proc) {
    VALUE obj = stringForceUTF8(arg);
    obj = rb_funcall2(proc, rb_intern("call"), 1, &obj);
    
    return obj;
}
#endif

#ifdef __3DS__
/* mkxp-z-3ds: Marshal.dump(object, file) writes many small pieces, and each costs as much as a large one
 * on the SD card. Write the result at once. */
RB_METHOD(_marshalDump) {
    VALUE marsh = rb_const_get(rb_cObject, rb_intern("Marshal"));
    const ID dump = rb_intern("_mkxp_dump_alias");
    if (argc < 2 || !RB_TYPE_P(argv[1], T_FILE))
        return rb_funcall2(marsh, dump, argc, argv);
    VALUE args[] = {argv[0], argc > 2 ? argv[2] : INT2FIX(-1)};
    VALUE data = rb_funcall2(marsh, dump, 2, args);
    rb_io_binmode(argv[1]);
    rb_io_write(argv[1], data);
    return argv[1];
}
#endif

RB_METHOD(_marshalLoad) {
    RB_UNUSED_PARAM;
#if RAPI_FULL < 270
    VALUE port, proc = Qnil;
    rb_get_args(argc, argv, "o|o", &port, &proc RB_ARG_END);
#else
    VALUE port;
    rb_get_args(argc, argv, "o", &port RB_ARG_END);
#endif
    
    VALUE utf8Proc;
#if RAPI_FULL < 270
    if (NIL_P(proc))
        
        utf8Proc = rb_proc_new(RUBY_METHOD_FUNC(stringForceUTF8), Qnil);
    else
        utf8Proc = rb_proc_new(RUBY_METHOD_FUNC(customProc), proc);
#else
    utf8Proc = rb_proc_new(stringForceUTF8, Qnil);
#endif
    
    VALUE marsh = rb_const_get(rb_cObject, rb_intern("Marshal"));
    
    VALUE v[] = {port, utf8Proc};
    return rb_funcall2(marsh, rb_intern("_mkxp_load_alias"), ARRAY_SIZE(v), v);
}
#endif

#ifdef __3DS__
/* mkxp-z-3ds: File.exist? and FileTest.exist? ask the SD card each time, which is slow, and games
 * ask several times per image and sound. Graphics and audio are answered from memory. */
RB_METHOD(fileExistCached) {
    if (argc == 1 && RB_TYPE_P(argv[0], T_STRING) && shState) {
        FileSystem::Existence e = shState->fileSystem().assetExists(StringValueCStr(argv[0]));
        if (e != FileSystem::UNKNOWN)
            return rb_bool_new(e == FileSystem::PRESENT);
    }
    return rb_funcallv(self, rb_intern("_mkxp_exist_alias"), argc, argv);
}
#endif

void fileIntBindingInit() {
#ifdef __3DS__
    for (VALUE owner : {rb_cFile, rb_mFileTest}) {
        rb_define_alias(rb_singleton_class(owner), "_mkxp_exist_alias", "exist?");
        rb_define_singleton_method(owner, "exist?", RUBY_METHOD_FUNC(fileExistCached), -1);
    }
#endif
    VALUE klass = rb_define_class("FileInt", rb_cIO);
#if RAPI_FULL > 187
    rb_define_alloc_func(klass, classAllocate<&FileIntType>);
#else
    rb_define_alloc_func(klass, FileIntAllocate);
#endif
    
    _rb_define_method(klass, "read", fileIntRead);
    _rb_define_method(klass, "getbyte", fileIntGetByte);
#if RAPI_FULL <= 187
    // Ruby doesn't see this as an initialized stream,
    // so either that has to be fixed or necessary
    // IO functions have to be overridden
    rb_define_alias(klass, "getc", "getbyte");
    _rb_define_method(klass, "pos", fileIntPos);
#endif
    _rb_define_method(klass, "binmode", fileIntBinmode);
    _rb_define_method(klass, "close", fileIntClose);
    
    _rb_define_module_function(rb_mKernel, "load_data", kernelLoadData);
    _rb_define_module_function(rb_mKernel, "save_data", kernelSaveData);
    
#if RAPI_FULL > 187
    /* We overload the built-in 'Marshal::load()' function to silently
     * insert our utf8proc that ensures all read strings will be
     * UTF-8 encoded */
    VALUE marsh = rb_const_get(rb_cObject, rb_intern("Marshal"));
    rb_define_alias(rb_singleton_class(marsh), "_mkxp_load_alias", "load");
    _rb_define_module_function(marsh, "load", _marshalLoad);
#ifdef __3DS__
    rb_define_alias(rb_singleton_class(marsh), "_mkxp_dump_alias", "dump");
    _rb_define_module_function(marsh, "dump", _marshalDump);
#endif
#endif
}
