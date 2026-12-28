/*
 * C++ ABI & libstdc++ host symbol table exported to Gadget3000 ELF apps.
 * Keeps C++17 ELF binaries tiny and 100% pure -fPIC without linking static
 * non-PIC libstdc++.a code into every .elf file.
 */
#include <stddef.h>
#include "esp_elf.h"

extern "C" {

/* C++ ABI & RTTI */
extern void __cxa_guard_acquire(void);
extern void __cxa_guard_release(void);
extern void __cxa_pure_virtual(void);
extern void __dynamic_cast(void);

extern void _Znwj(void);     /* operator new(size_t) */
extern void _Znaj(void);     /* operator new[](size_t) */
extern void _ZdlPv(void);    /* operator delete(void*) */
extern void _ZdlPvj(void);   /* operator delete(void*, size_t) */
extern void _ZdaPv(void);    /* operator delete[](void*) */
extern void _ZdaPvj(void);   /* operator delete[](void*, size_t) */

extern char _ZTVN10__cxxabiv117__class_type_infoE[];
extern char _ZTVN10__cxxabiv120__si_class_type_infoE[];
extern char _ZTVN10__cxxabiv121__vmi_class_type_infoE[];

/* std::__cxx11::basic_string<char> */
extern void _ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE17find_first_not_ofEcj(void);
extern void _ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE4findEcj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_disposeEv(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_replaceEjjPKcj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE12_M_constructEjc(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE14_M_replace_auxEjjjc(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE6appendEPKc(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE7reserveEj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE8_M_eraseEjj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_appendEPKcj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_assignERKS4_(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_createERjj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_mutateEjjPKcj(void);
extern void _ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEC1EOS4_(void);

/* std::list & std::map / std::set red-black tree */
extern void _ZNSt8__detail15_List_node_base11_M_transferEPS0_S1_(void);
extern void _ZNSt8__detail15_List_node_base7_M_hookEPS0_(void);
extern void _ZNSt8__detail15_List_node_base9_M_unhookEv(void);
extern void _ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base(void);
extern void _ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base(void);
extern void _ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_(void);

/* std::__throw_* helpers */
extern void _ZSt17__throw_bad_allocv(void);
extern void _ZSt19__throw_logic_errorPKc(void);
extern void _ZSt20__throw_length_errorPKc(void);
extern void _ZSt20__throw_out_of_rangePKc(void);
extern void _ZSt24__throw_out_of_range_fmtPKcz(void);
extern void _ZSt25__throw_bad_function_callv(void);
extern void _ZSt28__throw_bad_array_new_lengthv(void);

/* std::filesystem & std::error_category */
extern void _ZNKSt10filesystem7__cxx114path11parent_pathEv(void);
extern void _ZNKSt10filesystem7__cxx114path5_List13_Impl_deleterclEPNS2_5_ImplE(void);
extern void _ZNSt10filesystem18create_directoriesERKNS_7__cxx114pathERSt10error_code(void);
extern void _ZNSt10filesystem7__cxx114path14_M_split_cmptsEv(void);
extern void _ZNSt10filesystem7__cxx114path5_ListC1Ev(void);
extern void _ZNSt3_V215system_categoryEv(void);

/* std::cout, ostream & chrono */
extern char _ZSt4cout[];
extern void _ZSt16__ostream_insertIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_ES6_PKS3_i(void);
extern void _ZNSt6chrono3_V212steady_clock3nowEv(void);

#define CXX_SYM(s) { #s, (void *)(s) }

static const struct esp_elfsym g_g3k_elf_cxx_syms[] = {
    CXX_SYM(__cxa_guard_acquire),
    CXX_SYM(__cxa_guard_release),
    CXX_SYM(__cxa_pure_virtual),
    CXX_SYM(__dynamic_cast),

    CXX_SYM(_Znwj),
    CXX_SYM(_Znaj),
    CXX_SYM(_ZdlPv),
    CXX_SYM(_ZdlPvj),
    CXX_SYM(_ZdaPv),
    CXX_SYM(_ZdaPvj),

    CXX_SYM(_ZTVN10__cxxabiv117__class_type_infoE),
    CXX_SYM(_ZTVN10__cxxabiv120__si_class_type_infoE),
    CXX_SYM(_ZTVN10__cxxabiv121__vmi_class_type_infoE),

    CXX_SYM(_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE17find_first_not_ofEcj),
    CXX_SYM(_ZNKSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE4findEcj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_disposeEv),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_replaceEjjPKcj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE12_M_constructEjc),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE14_M_replace_auxEjjjc),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE6appendEPKc),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE7reserveEj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE8_M_eraseEjj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_appendEPKcj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_assignERKS4_),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_createERjj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_mutateEjjPKcj),
    CXX_SYM(_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEC1EOS4_),

    CXX_SYM(_ZNSt8__detail15_List_node_base11_M_transferEPS0_S1_),
    CXX_SYM(_ZNSt8__detail15_List_node_base7_M_hookEPS0_),
    CXX_SYM(_ZNSt8__detail15_List_node_base9_M_unhookEv),
    CXX_SYM(_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base),
    CXX_SYM(_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base),
    CXX_SYM(_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_),

    CXX_SYM(_ZSt17__throw_bad_allocv),
    CXX_SYM(_ZSt19__throw_logic_errorPKc),
    CXX_SYM(_ZSt20__throw_length_errorPKc),
    CXX_SYM(_ZSt20__throw_out_of_rangePKc),
    CXX_SYM(_ZSt24__throw_out_of_range_fmtPKcz),
    CXX_SYM(_ZSt25__throw_bad_function_callv),
    CXX_SYM(_ZSt28__throw_bad_array_new_lengthv),

    CXX_SYM(_ZNKSt10filesystem7__cxx114path11parent_pathEv),
    CXX_SYM(_ZNKSt10filesystem7__cxx114path5_List13_Impl_deleterclEPNS2_5_ImplE),
    CXX_SYM(_ZNSt10filesystem18create_directoriesERKNS_7__cxx114pathERSt10error_code),
    CXX_SYM(_ZNSt10filesystem7__cxx114path14_M_split_cmptsEv),
    CXX_SYM(_ZNSt10filesystem7__cxx114path5_ListC1Ev),
    CXX_SYM(_ZNSt3_V215system_categoryEv),

    CXX_SYM(_ZSt4cout),
    CXX_SYM(_ZSt16__ostream_insertIcSt11char_traitsIcEERSt13basic_ostreamIT_T0_ES6_PKS3_i),
    CXX_SYM(_ZNSt6chrono3_V212steady_clock3nowEv),

    ESP_ELFSYM_END
};

const struct esp_elfsym *g3k_elf_get_cxx_syms(void)
{
    return g_g3k_elf_cxx_syms;
}

} /* extern "C" */
