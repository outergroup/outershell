"""Compile the Windows storage command logic with fake runtimes on macOS/Linux."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'Windows/ContainerStorage.inc').read_text()
start = source.index('static bool storage_saved_definitions(')
end = source.index('static bool storage_inventory(', start)
source = source[:start] + '''static bool storage_saved_definitions(StringBuilder *out, const char *excluding) {
    (void)excluding; append(out, definitions); return definitions_ok;
}
''' + source[end:]
value = (root/'Windows/ContainerValue.inc').read_text()
value = value[:value.index('static bool container_empty_snapshot(')].replace('"../Backend/', '"Backend/')
definitions = (root/'Windows/ContainerDefinitions.inc').read_text()
uuid = definitions[:definitions.index('static char *container_directory(')]
arguments = definitions[definitions.index('typedef struct { char **values;'):definitions.index('static bool container_configuration_array(')]
preamble = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wchar.h>
#include "Backend/OuterShellBuffer.h"
#include "Backend/OuterShellJSON.h"
#define CP_UTF8 65001
#define WC_ERR_INVALID_CHARS 0
#define _stricmp strcasecmp
static int WideCharToMultiByte(unsigned page, unsigned flags, const wchar_t *text, int count, char *out, int capacity, void *a, void *b) {
    (void)page;(void)flags;(void)a;(void)b;
    if (count != 1 || capacity < 1 || text[0] > 127) return 0;
    out[0]=(char)text[0]; return 1;
}
typedef enum {RUNTIME_WSL,RUNTIME_WSLC,RUNTIME_DOCKER,RUNTIME_TAR} ContainerRuntime;
typedef struct {int dummy;} Wsl;
typedef struct {Wsl *owner; ContainerRuntime container; char *id;} Distribution;
static void *win_alloc(size_t n) {return calloc(1,n);}
static char *win_strdup(const char *s) {return strdup(s);}
static void append(StringBuilder *b,const char *s) {assert(sb_append(b,s));}
static void bytes(StringBuilder *b,const void *s,size_t n) {assert(sb_append_n(b,s,n));}
static const char *definitions="", *listing="", *container_list="[]", *inspection="[]";
static bool definitions_ok=true, removal_ok=true;
static int removed=0, caches=0, inventory_reads=0, change_on_read=0;
static bool capture_runtime(Wsl *w,const char *const *args,StringBuilder *out,ContainerRuntime runtime) {
    (void)w;
    if(!strcmp(args[0],"image")&&!strcmp(args[1],"list")) {
        inventory_reads++;
        append(out,change_on_read && inventory_reads>=change_on_read ? "[]" : listing); return true;
    }
    if(!strcmp(args[0],"ps")||!strcmp(args[0],"list")) {append(out,container_list);return true;}
    if(!strcmp(args[0],"inspect")) {append(out,inspection);return true;}
    if(!strcmp(args[0],"image")&&(!strcmp(args[1],"rm")||!strcmp(args[1],"delete"))) {
        assert(args[3]==NULL); assert(!strcmp(args[1],runtime==RUNTIME_DOCKER?"rm":"delete"));
        if(removal_ok) removed++; return removal_ok;
    }
    if(!strcmp(args[0],"builder")) {
        assert(runtime==RUNTIME_DOCKER);assert(!strcmp(args[3],"--filter"));assert(!strcmp(args[4],"until=168h"));
        assert(!strcmp(args[5],"--keep-storage"));assert(!strcmp(args[6],"10GB"));caches++;return true;
    }
    assert(!"Unexpected runtime command");return false;
}
'''
main = r'''
#define ID "11111111-1111-1111-1111-111111111111"
#define REF "outershell/managed-" ID ":latest"
#define IMAGE "{\"Repository\":\"outershell/managed-" ID "\",\"Tag\":\"latest\",\"ID\":\"sha256:one\"}"
static OrwvValue *request, *result;
static bool run(Wsl *w, const char *operation, const char *provider, const char *reference) {
    orwv_free(request); orwv_free(result);
    request = orwv_dictionary(); result = orwv_dictionary();
    container_set_text(request, "runtimeProviderID", provider);
    if (reference) {
        OrwvValue *images = orwv_array();
        orwv_array_append(images, orwv_string(reference));
        container_set(request, "images", images);
    }
    return storage_request(w, request, operation, result);
}
static bool failed_with(const char *text) {
    const OrwvValue *failures = orwv_dictionary_get(orwv_dictionary_get(result, "storage"), "failures");
    char *failure = orwv_copy_string(orwv_array_at(failures, 0));
    bool match = orwv_count(failures) == 1 && failure && strstr(failure, text);
    free(failure);
    return match;
}
static OrwvValue *parse(const char *text) {return container_runtime_object(text, strlen(text));}
static bool repaired(const char *text, size_t length, const char *expected) {
    OrwvValue *value = container_text_n(text, length);
    char *copy = orwv_copy_string(value);
    bool match = copy && !strcmp(copy, expected);
    free(copy); orwv_free(value);
    return match;
}
static void test_values(void) {
    OrwvValue *value = parse("{\"a\":\"caf\\u00e9 \\ud83c\\udf3f\",\"n\":null,\"i\":12,\"neg\":-1,\"f\":1.5,\"big\":131072,\"t\":true,\"l\":[{\"x\":\"y\"},null]} trailing");
    assert(value);
    char *text = container_string(value, "a");
    assert(text && !strcmp(text, "caf\xc3\xa9 \xf0\x9f\x8c\xbf")); free(text);
    assert(!orwv_dictionary_get(value, "n") && !container_string(value, "i") && !container_string(NULL, "a"));
    assert(container_number(value, "i", 7) == 12 && container_number(value, "missing", 7) == 7);
    assert(!container_number(value, "neg", 7) && !container_number(value, "f", 7) && !container_number(value, "a", 7));
    assert(container_number(value, "big", 7) == 131072);
    assert(container_flag(value, "t") && !container_flag(value, "a") && !container_flag(value, "missing"));
    assert(orwv_count(orwv_dictionary_get(value, "l")) == 1);
    OrwvValue *copy = container_copy(value), *missing = container_copy_array(value, "missing");
    StringBuilder a = {0}, b = {0};
    assert(container_value_encode(value, &a) && container_value_encode(copy, &b) && a.length == b.length && !memcmp(a.data, b.data, a.length));
    orwv_free(copy); copy = container_dictionary_decode(&a); assert(copy); orwv_free(copy);
    assert(missing->type == ORWV_ARRAY && !orwv_count(missing));
    orwv_free(missing); orwv_free(value); free(a.data); free(b.data);
    OrwvValue *array = orwv_array(); StringBuilder encoded = {0};
    assert(container_value_encode(array, &encoded) && !container_dictionary_decode(&encoded));
    orwv_free(array); free(encoded.data); encoded = (StringBuilder){0}; assert(!container_dictionary_decode(&encoded));
    const char *malformed[] = {"", "[]", "{", "{\"a\"", "{\"a\":", "{\"a\":1", "{\"a\":tru}", "{\"a\":01x}", "{a:1}", "{\"a\":\"\\q\"}"};
    for (size_t i = 0; i < sizeof(malformed) / sizeof(*malformed); i++) assert(!parse(malformed[i]));
    assert(repaired("plain", 5, "plain") && repaired("", 0, ""));
    assert(repaired("a\xff" "b", 3, "a\xef\xbf\xbd" "b") && repaired("\xe2\x82", 2, "\xef\xbf\xbd\xef\xbf\xbd"));
    assert(repaired("\xff\xf0\x9f\x8c\xbf", 5, "\xef\xbf\xbd\xf0\x9f\x8c\xbf"));
}
int main(void) {
    Wsl w={0};StorageImage *images=NULL;
    listing="[" IMAGE "]";
    assert(storage_inventory(&w,RUNTIME_WSLC,NULL,&images));assert(storage_candidate(images,REF));storage_images_free(images);images=NULL;
    listing=IMAGE "\n";
    assert(storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(storage_candidate(images,REF));storage_images_free(images);images=NULL;
    definitions="FROM alias@sha256:manifest";
    assert(storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(!storage_candidate(images,REF));storage_images_free(images);images=NULL;
    definitions="FROM " REF;
    assert(storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(!storage_candidate(images,REF));storage_images_free(images);images=NULL;
    definitions="";container_list="[{\"ID\":\"container\"}]";inspection="[{\"Image\":\"sha256:one\"}]";
    assert(storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(!storage_candidate(images,REF));storage_images_free(images);images=NULL;
    container_list="[]";
    listing=IMAGE "\n{\"Repository\":\"alias\",\"Tag\":\"latest\",\"ID\":\"sha256:one\"}";
    definitions="FROM alias:latest";
    assert(storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(!storage_candidate(images,REF));storage_images_free(images);images=NULL;
    listing="[{\"Repository\":\"broken\"}]";definitions="";
    assert(!storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));assert(!images);
    listing=IMAGE; definitions_ok=false;assert(!storage_inventory(&w,RUNTIME_DOCKER,NULL,&images));definitions_ok=true;
    assert(!run(&w,"cleanContainerStorage","docker","ubuntu:latest"));assert(!removed);
    inventory_reads=0;change_on_read=2;
    assert(run(&w,"cleanContainerStorage","docker",REF));assert(!removed);assert(failed_with("now in use"));change_on_read=0;
    removal_ok=false;assert(run(&w,"cleanContainerStorage","docker",REF));assert(!removed);assert(failed_with("deletion failed"));
    removal_ok=true;assert(run(&w,"cleanContainerStorage","docker",REF));assert(removed==1);
    assert(!run(&w,"cleanContainerStorage","docker",NULL));assert(removed==1);
    assert(run(&w,"cleanContainerBuildCache","docker",NULL));assert(caches==1);
    assert(!run(&w,"cleanContainerBuildCache","wsl.container",REF));assert(caches==1);
    assert(run(&w,"cleanContainerStorage","wsl.container",REF));assert(removed==2);
    assert(!run(&w,"containerStorage","podman",NULL));
    orwv_free(request);orwv_free(result);
    test_values();
    assert(storage_owned_reference("outershell/container-base:18"));assert(storage_owned_reference("outershell/container-base:20"));assert(storage_owned_reference("outershell/container-base:21"));assert(storage_owned_reference("outershell/container-base:24"));assert(!storage_owned_reference("outershell/container-base:custom"));assert(!storage_owned_reference("outershell/support:latest"));
    assert(storage_owned_reference("outershell/container-base:17"));assert(!storage_owned_reference("outershell/managed-invalid:latest"));
    Distribution d={&w,RUNTIME_DOCKER,ID};removal_ok=false;assert(!storage_remove_container_image(&d));
    puts("PASS: Windows Docker/WSLC inventories, namespaces, saved references, aliases, malformed inventories, revalidation, failure reporting, non-forced deletion, and bounded Docker cache cleanup");
}
'''
with tempfile.TemporaryDirectory(prefix='outer-storage-c-') as temporary:
    directory=Path(temporary)
    path=directory/'test.c'
    path.write_text(preamble+value+uuid+arguments+source+main)
    subprocess.run(['cc','-std=c17','-D_DARWIN_C_SOURCE','-D_POSIX_C_SOURCE=200809L','-Wall','-Wextra','-Werror','-Wno-unused-function','-fsanitize=address,undefined','-I',str(root),str(path),str(root/'Backend/OuterShellBuffer.c'),'-o',str(directory/'test')],check=True)
    subprocess.run([str(directory/'test')],check=True)
