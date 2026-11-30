/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The kernel linker class of the wasm kernel. A wasm module has no ELF
 * dynamic section and no symbol table the kernel can read, and it cannot
 * load code, so this class only describes the kernel itself: the linker
 * file "kernel", whose linker sets come from the __start_set_* and
 * __stop_set_* symbols wasm-ld defines. There are no loadable modules and
 * no symbol lookup by name.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/linker.h>
#include <sys/linker_set.h>
#include <sys/module.h>

#include "linker_if.h"

/*
 * The linker sets kern_linker.c looks up in a linker file. A set that is
 * empty in this kernel has no __start/__stop symbols; the weak references
 * are then NULL.
 */
#define	WASM_SET(name)							\
	extern void *__CONCAT(__start_set_, name)[] __weak_symbol;	\
	extern void *__CONCAT(__stop_set_, name)[] __weak_symbol;
WASM_SET(modmetadata_set)
WASM_SET(sysinit_set)
WASM_SET(sysuninit_set)
WASM_SET(sysctl_set)
WASM_SET(exterr_cats)

static const struct wasm_set {
	const char	*name;
	void		**start;
	void		**stop;
} wasm_sets[] = {
#define	WASM_SET_ENTRY(name)						\
	{ #name, __CONCAT(__start_set_, name), __CONCAT(__stop_set_, name) }
	WASM_SET_ENTRY(modmetadata_set),
	WASM_SET_ENTRY(sysinit_set),
	WASM_SET_ENTRY(sysuninit_set),
	WASM_SET_ENTRY(sysctl_set),
	WASM_SET_ENTRY(exterr_cats),
};

static int
link_wasm_lookup_set(linker_file_t lf __unused, const char *name,
    void ***startp, void ***stopp, int *countp)
{
	const struct wasm_set *s;

	for (s = wasm_sets; s < wasm_sets + nitems(wasm_sets); s++) {
		if (strcmp(s->name, name) != 0)
			continue;
		if (s->start == NULL || s->stop == NULL)
			return (ESRCH);
		if (startp != NULL)
			*startp = s->start;
		if (stopp != NULL)
			*stopp = s->stop;
		if (countp != NULL)
			*countp = s->stop - s->start;
		return (0);
	}
	return (ESRCH);
}

static int
link_wasm_lookup_symbol(linker_file_t lf __unused, const char *name __unused,
    c_linker_sym_t *sym __unused)
{
	return (ENOENT);
}

static int
link_wasm_symbol_values(linker_file_t lf __unused, c_linker_sym_t sym __unused,
    linker_symval_t *symval __unused)
{
	return (ENOENT);
}

static int
link_wasm_search_symbol(linker_file_t lf __unused, caddr_t value __unused,
    c_linker_sym_t *sym __unused, long *diffp __unused)
{
	return (ENOENT);
}

static int
link_wasm_each_function_name(linker_file_t lf __unused,
    linker_function_name_callback_t callback __unused, void *opaque __unused)
{
	return (0);
}

static int
link_wasm_each_function_nameval(linker_file_t lf __unused,
    linker_function_nameval_callback_t callback __unused,
    void *opaque __unused)
{
	return (0);
}

static int
link_wasm_load_file(linker_class_t cls __unused, const char *filename __unused,
    linker_file_t *result __unused)
{
	/* No loadable modules. */
	return (ENOEXEC);
}

static kobj_method_t link_wasm_methods[] = {
	KOBJMETHOD(linker_lookup_symbol,	link_wasm_lookup_symbol),
	KOBJMETHOD(linker_lookup_debug_symbol,	link_wasm_lookup_symbol),
	KOBJMETHOD(linker_symbol_values,	link_wasm_symbol_values),
	KOBJMETHOD(linker_debug_symbol_values,	link_wasm_symbol_values),
	KOBJMETHOD(linker_search_symbol,	link_wasm_search_symbol),
	KOBJMETHOD(linker_lookup_set,		link_wasm_lookup_set),
	KOBJMETHOD(linker_each_function_name,	link_wasm_each_function_name),
	KOBJMETHOD(linker_each_function_nameval, link_wasm_each_function_nameval),
	KOBJMETHOD(linker_load_file,		link_wasm_load_file),
	KOBJMETHOD_END
};

static struct linker_class link_wasm_class = {
	"wasm", link_wasm_methods, sizeof(struct linker_file)
};

static void
link_wasm_init(void *arg __unused)
{
	linker_add_class(&link_wasm_class);
	linker_kernel_file = linker_make_file("kernel", &link_wasm_class);
	if (linker_kernel_file == NULL)
		panic("link_wasm_init: cannot create the kernel's linker file");
	linker_kernel_file->address = 0;
	linker_kernel_file->size = 0;
	linker_kernel_file->flags |= LINKER_FILE_LINKED;
}
SYSINIT(link_wasm, SI_SUB_KLD, SI_ORDER_THIRD, link_wasm_init, NULL);
