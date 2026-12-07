// Composition and fixed products on GCC trees. This is not a C parser.
// Quantum function definitions are templates whose effects are checked again
// at each caller by the ordinary quantum semantic pass.
tree expand_quantum_program(tree value);
bool standard_integer_division(tree fn);
bool standard_memory_compare(tree fn);
bool standard_string_length(tree fn);
bool standard_string_span(tree fn);
bool standard_string_copy(tree fn);
std::string standard_string_search(tree fn);
bool standard_memory_set(tree fn);
bool standard_memory_copy(tree fn, bool &move);
std::string standard_ctype(tree call);
std::string standard_float_math(tree fn, int nargs);
std::map<tree, std::map<std::string, tree>> quantum_products;
// An ordinary prototype can precede a later quant definition. Retain the
// classical uses by assembler symbol so that redeclarations cannot hide them.
std::map<std::string, location_t> classical_function_references;

std::string function_symbol(tree fn) {
    return IDENTIFIER_POINTER(DECL_ASSEMBLER_NAME(fn));
}

void record_classical_function_reference(tree fn, location_t location, bool address) {
    if (!fn || TREE_CODE(fn) != FUNCTION_DECL || !DECL_NAME(fn) ||
        lookup_attribute("cket_intrinsic", DECL_ATTRIBUTES(fn)))
        return;
    if (quantum_function(fn)) {
        if (address)
            error_at(location,
                     "|c>: quantum function pointers need a checked quantum calling convention");
        return;
    }
    classical_function_references.emplace(function_symbol(fn), location);
}

void record_global_function_references(void *event, void *) {
    tree decl = static_cast<tree>(event);
    propagate_typedef_quant(decl);
    if (TREE_CODE(decl) != VAR_DECL || !DECL_INITIAL(decl) ||
        (DECL_CONTEXT(decl) && TREE_CODE(DECL_CONTEXT(decl)) == FUNCTION_DECL))
        return;
    auto reference = [](tree *node, int *walk, void *) -> tree {
        if (TREE_CODE(*node) == ADDR_EXPR && TREE_CODE(TREE_OPERAND(*node, 0)) == FUNCTION_DECL) {
            record_classical_function_reference(TREE_OPERAND(*node, 0), at(*node), true);
            *walk = 0;
        } else if (DECL_P(*node) || TYPE_P(*node))
            *walk = 0;
        return NULL_TREE;
    };
    walk_tree_without_duplicates(&DECL_INITIAL(decl), reference, nullptr);
}

struct QuantumReference {
    std::vector<tree> elements;
    int64_t offset = 0;
    uint64_t leaves_per_element = 1;
    tree element_type = NULL_TREE;
    tree address = NULL_TREE;
    tree product_root = NULL_TREE;
    std::string product_prefix;
    uint64_t product_count = 0;
    tree dynamic_index = NULL_TREE;

    size_t count() const {
        return leaves_per_element ? elements.size() / leaves_per_element : elements.size();
    }
};

std::map<tree, QuantumReference> quantum_references;
// Compile-time aliases carry addresses only; they never expose a quantum placeholder to CPU.
std::map<tree, tree> quantum_pointer_aliases;
std::set<tree> quantum_division_products;
bool resolve_quantum_reference(tree value, QuantumReference &reference);
tree reference_element(tree value);
#include "quantum_heap.inc"

bool gcc_quantum_sanitizer_guard(tree value) {
    if (!value)
        return false;
    if (TREE_CODE(value) == CALL_EXPR && CALL_EXPR_FN(value) == NULL_TREE &&
        CALL_EXPR_IFN(value) == IFN_UBSAN_BOUNDS)
        return true;
    if (TREE_CODE(value) != COND_EXPR)
        return false;
    tree check = TREE_OPERAND(value, 1), absent = TREE_OPERAND(value, 2);
    if (!check || TREE_CODE(check) != CALL_EXPR || !absent || TREE_CODE(absent) != VOID_CST)
        return false;
    tree fn = get_callee_fndecl(check);
    return fn && (fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_DIVREM_OVERFLOW) ||
                  fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_DIVREM_OVERFLOW_ABORT) ||
                  fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_SHIFT_OUT_OF_BOUNDS) ||
                  fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_SHIFT_OUT_OF_BOUNDS_ABORT) ||
                  fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_VLA_BOUND_NOT_POSITIVE) ||
                  fndecl_built_in_p(fn, BUILT_IN_UBSAN_HANDLE_VLA_BOUND_NOT_POSITIVE_ABORT));
}

tree strip_sanitizer_wrapper(tree node) {
    while (node && TREE_CODE(node) == COMPOUND_EXPR &&
           gcc_quantum_sanitizer_guard(TREE_OPERAND(node, 0)))
        node = TREE_OPERAND(node, 1);
    return node;
}

tree constant_array_index(tree node) {
    node = strip_sanitizer_wrapper(strip(node));
    while (node && TREE_CODE(node) == SAVE_EXPR)
        node = strip_sanitizer_wrapper(strip(TREE_OPERAND(node, 0)));
    return node ? strip(fold(node)) : node;
}

bool quantum_pure_expression(tree value) {
    if (!value)
        return true;
    auto code = TREE_CODE(value);
    if (cpu_guarded_captures.count(value))
        return true;
    auto heap = quantum_heap_accesses.find(value);
    if (heap != quantum_heap_accesses.end())
        return quantum_pure_expression(heap->second.index);
    // GCC marks sanitizer wrappers as effectful/volatile. Judge the actual
    // deferred operand first; genuine volatile reads still fail below.
    if (code == COMPOUND_EXPR && gcc_quantum_sanitizer_guard(TREE_OPERAND(value, 0)))
        return quantum_pure_expression(TREE_OPERAND(value, 1));
    // These SAVE_EXPR nodes are generated only after checked, nonvolatile
    // CPU byte reads. Their composed predicates remain pure captures.
    if (cpu_byte_saves.count(value))
        return true;
    auto indexed = quantum_indexed_read_indices.find(value);
    if (indexed != quantum_indexed_read_indices.end())
        return indexed->second && quantum_pure_expression(indexed->second);
    auto program = quantum_value_programs.find(value);
    if (program != quantum_value_programs.end() && program->second.result &&
        program->second.updates.empty()) {
        for (tree step : program->second.prefix)
            if (TREE_CODE(step) != DECL_EXPR && !quantum_pure_expression(TREE_OPERAND(step, 1)))
                return false;
        return quantum_pure_expression(program->second.result);
    }
    if (quantum(value) || CONSTANT_CLASS_P(value) || TYPE_P(value))
        return true;
    // A quantum Boolean conversion can give an arithmetic result a volatile
    // type. Only storage accesses observe that qualifier. Recurse through
    // computed results so GCC's pure UBSan wrappers remain recognizable;
    // genuine volatile declarations and reference reads still fail here.
    bool storage = DECL_P(value) || TREE_CODE_CLASS(code) == tcc_reference;
    if (!has_quantum(value) && (TREE_THIS_VOLATILE(value) ||
                                (storage && TREE_TYPE(value) && TYPE_VOLATILE(TREE_TYPE(value)))))
        return false;
    if (!has_quantum(value) && supported_quantum_scalar(TREE_TYPE(value)) &&
        !TREE_SIDE_EFFECTS(value) && !TREE_THIS_VOLATILE(value) && !TYPE_VOLATILE(TREE_TYPE(value)))
        return true;
    if (DECL_P(value))
        return TREE_CODE(value) == VAR_DECL && !TREE_THIS_VOLATILE(value);
    if (code == CALL_EXPR && standard_scalar_absolute(get_callee_fndecl(value)))
        return call_expr_nargs(value) == 1 && quantum_pure_expression(CALL_EXPR_ARG(value, 0));
    if (code == CALL_EXPR && !standard_ctype(value).empty())
        return call_expr_nargs(value) == 1 && quantum_pure_expression(CALL_EXPR_ARG(value, 0));
    if (code == CALL_EXPR &&
        !standard_float_math(get_callee_fndecl(value), call_expr_nargs(value)).empty()) {
        for (int i = 0; i < call_expr_nargs(value); ++i)
            if (!quantum_pure_expression(CALL_EXPR_ARG(value, i)))
                return false;
        return true;
    }
    if (code == CALL_EXPR || code == MODIFY_EXPR || code == INIT_EXPR || code == COMPOUND_EXPR ||
        code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
        code == POSTDECREMENT_EXPR || code == ADDR_EXPR)
        return false;
    if (!EXPR_P(value))
        return false;
    for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
        if (!quantum_pure_expression(TREE_OPERAND(value, i)))
            return false;
    return true;
}

std::set<tree> quantum_switch_conds;

tree clone_quantum_tree(tree value, std::map<tree, tree> &bindings) {
    if (!value)
        return value;
    auto bound = bindings.find(value);
    if (bound != bindings.end())
        return bound->second;
    if (DECL_P(value) || TYPE_P(value) || CONSTANT_CLASS_P(value))
        return value;
    if (TREE_CODE(value) == STATEMENT_LIST) {
        tree result = alloc_stmt_list();
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it))
            append(&result, clone_quantum_tree(tsi_stmt(it), bindings));
        return result;
    }
    if (TREE_CODE(value) == BIND_EXPR) {
        tree result = copy_node(value), first = NULL_TREE, last = NULL_TREE;
        for (tree var = BIND_EXPR_VARS(value); var; var = DECL_CHAIN(var)) {
            tree fresh = copy_node(var);
            DECL_CONTEXT(fresh) = active_function;
            DECL_CHAIN(fresh) = NULL_TREE;
            bindings[var] = fresh;
            if (!first)
                first = fresh;
            else
                DECL_CHAIN(last) = fresh;
            last = fresh;
        }
        for (tree var = BIND_EXPR_VARS(value); var; var = DECL_CHAIN(var))
            if (DECL_INITIAL(var))
                DECL_INITIAL(bindings[var]) = clone_quantum_tree(DECL_INITIAL(var), bindings);
        BIND_EXPR_VARS(result) = first;
        BIND_EXPR_BODY(result) = clone_quantum_tree(BIND_EXPR_BODY(value), bindings);
        BIND_EXPR_BLOCK(result) = NULL_TREE;
        return result;
    }
    tree result = copy_node(value);
    if (quantum_switch_conds.count(value))
        quantum_switch_conds.insert(result);
    // GCC shares SAVE_EXPR to evaluate a CPU operand once. Preserve that
    // identity across all references within this function/iteration clone.
    if (TREE_CODE(value) == SAVE_EXPR)
        bindings[value] = result;
    if (TREE_CODE(value) == DECL_EXPR) {
        tree original = DECL_EXPR_DECL(value);
        if (!bindings.count(original)) {
            tree fresh = copy_node(original);
            DECL_CONTEXT(fresh) = active_function;
            DECL_CHAIN(fresh) = NULL_TREE;
            bindings[original] = fresh;
            if (DECL_INITIAL(original))
                DECL_INITIAL(fresh) = clone_quantum_tree(DECL_INITIAL(original), bindings);
        }
        DECL_EXPR_DECL(result) = bindings[original];
        return result;
    }
    if (TREE_CODE(value) == CONSTRUCTOR) {
        vec<constructor_elt, va_gc> *elts = NULL;
        unsigned ix;
        tree index, element;
        FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(value), ix, index, element)
        CONSTRUCTOR_APPEND_ELT(elts, index, clone_quantum_tree(element, bindings));
        CONSTRUCTOR_ELTS(result) = elts;
        return result;
    }
    if (EXPR_P(value)) {
        for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
            TREE_OPERAND(result, i) = clone_quantum_tree(TREE_OPERAND(value, i), bindings);
        auto rclass = TREE_CODE_CLASS(TREE_CODE(result));
        if ((rclass == tcc_unary || rclass == tcc_binary || rclass == tcc_comparison) &&
            TREE_TYPE(result) && !has_quantum(result) && quantum_pure_expression(result))
            return fold(result);
        return result;
    }
    return result;
}

bool empty_switch_stmt(tree value) {
    return !value || TREE_CODE(value) == PREDICT_EXPR ||
           (TREE_CODE(value) == NOP_EXPR && TREE_TYPE(value) == void_type_node);
}

void collect_switch_body_statements(tree body, std::vector<tree> &stmts) {
    if (!body)
        return;
    if (TREE_CODE(body) == STATEMENT_LIST) {
        for (auto it = tsi_start(body); !tsi_end_p(it); tsi_next(&it))
            collect_switch_body_statements(tsi_stmt(it), stmts);
        return;
    }
    stmts.push_back(body);
}

void count_switch_hazards(tree value, unsigned &breaks, unsigned &cases) {
    if (!value)
        return;

    struct Counters {
        unsigned *breaks;
        unsigned *cases;
    } counters{&breaks, &cases};

    auto inspect = [](tree *node, int *walk, void *data) -> tree {
        auto &c = *static_cast<Counters *>(data);
        auto code = TREE_CODE(*node);
        if (code == BREAK_STMT)
            ++*c.breaks;
        else if (code == CASE_LABEL_EXPR)
            ++*c.cases;
        if (DECL_P(*node) || TYPE_P(*node) || code == WHILE_STMT || code == DO_STMT ||
            code == FOR_STMT || code == LOOP_EXPR || code == SWITCH_STMT)
            *walk = 0;
        return NULL_TREE;
    };
    walk_tree(&value, inspect, &counters, nullptr);
}

bool can_terminate_switch_branch(tree node, bool allow_implicit_end, unsigned &stripped_breaks) {
    if (empty_switch_stmt(node))
        return allow_implicit_end;
    auto code = TREE_CODE(node);
    if (code == BREAK_STMT) {
        ++stripped_breaks;
        return true;
    }
    if (code == RETURN_EXPR || code == CONTINUE_STMT)
        return true;
    if (code == BIND_EXPR)
        return can_terminate_switch_branch(
            BIND_EXPR_BODY(node), allow_implicit_end, stripped_breaks);
    if (code == STATEMENT_LIST) {
        tree last = NULL_TREE;
        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
            if (!empty_switch_stmt(tsi_stmt(it)))
                last = tsi_stmt(it);
        if (!last)
            return allow_implicit_end;
        return can_terminate_switch_branch(last, allow_implicit_end, stripped_breaks);
    }
    if (code == COND_EXPR && TREE_TYPE(node) == void_type_node) {
        unsigned yes_breaks = 0, no_breaks = 0;
        if (can_terminate_switch_branch(TREE_OPERAND(node, 1), false, yes_breaks) &&
            can_terminate_switch_branch(TREE_OPERAND(node, 2), false, no_breaks)) {
            stripped_breaks += yes_breaks + no_breaks;
            return true;
        }
        return allow_implicit_end;
    }
    return allow_implicit_end;
}

bool terminate_switch_branch(tree &node, bool allow_implicit_end) {
    if (empty_switch_stmt(node))
        return allow_implicit_end;
    auto code = TREE_CODE(node);
    if (code == BREAK_STMT) {
        node = build_empty_stmt(at(node));
        return true;
    }
    if (code == RETURN_EXPR || code == CONTINUE_STMT)
        return true;
    if (code == BIND_EXPR)
        return terminate_switch_branch(BIND_EXPR_BODY(node), allow_implicit_end);
    if (code == STATEMENT_LIST) {
        tree *last = nullptr;
        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
            if (!empty_switch_stmt(tsi_stmt(it)))
                last = tsi_stmt_ptr(it);
        if (!last)
            return allow_implicit_end;
        return terminate_switch_branch(*last, allow_implicit_end);
    }
    if (code == COND_EXPR && TREE_TYPE(node) == void_type_node) {
        tree yes = TREE_OPERAND(node, 1), no = TREE_OPERAND(node, 2);
        unsigned yes_breaks = 0, no_breaks = 0;
        if (can_terminate_switch_branch(yes, false, yes_breaks) &&
            can_terminate_switch_branch(no, false, no_breaks)) {
            terminate_switch_branch(yes, false);
            terminate_switch_branch(no, false);
            TREE_OPERAND(node, 1) = yes;
            TREE_OPERAND(node, 2) = no;
            return true;
        }
        return allow_implicit_end;
    }
    return allow_implicit_end;
}

tree expand_structured_switches(tree value);

tree expand_structured_switch(tree value) {
    if (!value || TREE_CODE(value) != SWITCH_STMT)
        return value;
    SWITCH_STMT_BODY(value) = expand_structured_switches(SWITCH_STMT_BODY(value));
    tree cond = SWITCH_STMT_COND(value);
    if (!cond || !INTEGRAL_TYPE_P(TREE_TYPE(cond)))
        return value;
    if (has_quantum(cond) && !quantum_pure_expression(cond))
        return value;
    tree body = SWITCH_STMT_BODY(value);
    while (body && TREE_CODE(body) == BIND_EXPR) {
        if (BIND_EXPR_VARS(body))
            return value;
        body = BIND_EXPR_BODY(body);
    }
    std::vector<tree> flat;
    collect_switch_body_statements(body, flat);

    struct CaseGroup {
        std::vector<tree> labels;
        std::vector<tree> stmts;
        bool is_default = false;
    };

    std::vector<CaseGroup> groups;
    bool seen_default = false;
    for (tree stmt : flat) {
        if (TREE_CODE(stmt) == CASE_LABEL_EXPR) {
            if ((CASE_LOW(stmt) && TREE_CODE(CASE_LOW(stmt)) != INTEGER_CST) ||
                (CASE_HIGH(stmt) && TREE_CODE(CASE_HIGH(stmt)) != INTEGER_CST))
                return value;
            if (groups.empty() || !groups.back().stmts.empty())
                groups.emplace_back();
            if (!CASE_LOW(stmt)) {
                if (seen_default)
                    return value;
                seen_default = true;
                groups.back().is_default = true;
            }
            groups.back().labels.push_back(stmt);
        } else {
            if (groups.empty()) {
                if (empty_switch_stmt(stmt))
                    continue;
                return value;
            }
            groups.back().stmts.push_back(stmt);
        }
    }
    if (groups.empty())
        return build_empty_stmt(at(value));
    std::vector<tree> group_bodies(groups.size(), NULL_TREE);
    for (size_t i = 0; i < groups.size(); ++i) {
        tree list = alloc_stmt_list();
        unsigned breaks = 0, cases = 0, stripped = 0;
        for (tree stmt : groups[i].stmts) {
            count_switch_hazards(stmt, breaks, cases);
            append(&list, stmt);
        }
        bool allow_implicit = (i + 1 == groups.size());
        if (cases != 0 || !can_terminate_switch_branch(list, allow_implicit, stripped) ||
            stripped != breaks)
            return value;
        group_bodies[i] = list;
    }
    for (size_t i = 0; i < groups.size(); ++i)
        terminate_switch_branch(group_bodies[i], i + 1 == groups.size());
    bool save_cond = TREE_SIDE_EFFECTS(cond) && !has_quantum(cond);
    tree saved = save_cond ? save_expr(cond) : NULL_TREE;
    bool used_cond = false;
    auto cond_instance = [cond, saved, &used_cond]() {
        used_cond = true;
        if (saved)
            return saved;
        std::map<tree, tree> bindings;
        return clone_quantum_tree(cond, bindings);
    };
    tree result = build_empty_stmt(at(value));
    for (size_t i = 0; i < groups.size(); ++i)
        if (groups[i].is_default)
            result = group_bodies[i];
    for (size_t i = groups.size(); i > 0; --i) {
        const auto &group = groups[i - 1];
        if (group.is_default)
            continue;
        tree group_cond = NULL_TREE;
        for (tree label : group.labels) {
            tree low = fold_convert(TREE_TYPE(cond), CASE_LOW(label));
            tree match = NULL_TREE;
            if (CASE_HIGH(label)) {
                tree high = fold_convert(TREE_TYPE(cond), CASE_HIGH(label));
                tree ge =
                    fold_build2_loc(at(label), GE_EXPR, boolean_type_node, cond_instance(), low);
                tree le =
                    fold_build2_loc(at(label), LE_EXPR, boolean_type_node, cond_instance(), high);
                match = fold_build2_loc(at(label), TRUTH_ANDIF_EXPR, boolean_type_node, ge, le);
            } else {
                match =
                    fold_build2_loc(at(label), EQ_EXPR, boolean_type_node, cond_instance(), low);
            }
            group_cond = group_cond
                             ? fold_build2_loc(
                                   at(label), TRUTH_ORIF_EXPR, boolean_type_node, group_cond, match)
                             : match;
        }
        result = build3_loc(at(group.labels.front()),
                            COND_EXPR,
                            void_type_node,
                            group_cond,
                            group_bodies[i - 1],
                            result);
    }
    if (has_quantum(cond))
        quantum_switch_conds.insert(result);
    if (saved && !used_cond) {
        tree sequence = alloc_stmt_list();
        append(&sequence, saved);
        append(&sequence, result);
        return sequence;
    }
    return result;
}

tree expand_structured_switches(tree value) {
    if (!value || DECL_P(value) || TYPE_P(value) || CONSTANT_CLASS_P(value))
        return value;
    auto code = TREE_CODE(value);
    if (code == BIND_EXPR) {
        BIND_EXPR_BODY(value) = expand_structured_switches(BIND_EXPR_BODY(value));
        return value;
    }
    if (code == STATEMENT_LIST) {
        tree result = alloc_stmt_list();
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it))
            append(&result, expand_structured_switches(tsi_stmt(it)));
        return result;
    }
    if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
        TREE_OPERAND(value, 1) = expand_structured_switches(TREE_OPERAND(value, 1));
        TREE_OPERAND(value, 2) = expand_structured_switches(TREE_OPERAND(value, 2));
        return value;
    }
    if (code == WHILE_STMT) {
        WHILE_BODY(value) = expand_structured_switches(WHILE_BODY(value));
        return value;
    }
    if (code == DO_STMT) {
        DO_BODY(value) = expand_structured_switches(DO_BODY(value));
        return value;
    }
    if (code == FOR_STMT) {
        FOR_INIT_STMT(value) = expand_structured_switches(FOR_INIT_STMT(value));
        FOR_BODY(value) = expand_structured_switches(FOR_BODY(value));
        return value;
    }
    if (code == SWITCH_STMT)
        return expand_structured_switch(value);
    return value;
}

tree attach_guard_fallback(tree node, tree fallback, bool &attached) {
    if (!node)
        return node;
    if (TREE_CODE(node) == BIND_EXPR && !BIND_EXPR_VARS(node))
        return build3_loc(at(node),
                          BIND_EXPR,
                          void_type_node,
                          NULL_TREE,
                          attach_guard_fallback(BIND_EXPR_BODY(node), fallback, attached),
                          NULL_TREE);
    if (TREE_CODE(node) == STATEMENT_LIST) {
        std::vector<tree> items;
        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
            if (!empty_switch_stmt(tsi_stmt(it)))
                items.push_back(tsi_stmt(it));
        if (items.size() == 1)
            return attach_guard_fallback(items.front(), fallback, attached);
        return node;
    }
    if (TREE_CODE(node) == COND_EXPR && TREE_TYPE(node) == void_type_node) {
        tree else_arm = TREE_OPERAND(node, 2);
        if (empty_switch_stmt(else_arm)) {
            attached = true;
            return build3_loc(at(node),
                              COND_EXPR,
                              void_type_node,
                              TREE_OPERAND(node, 0),
                              TREE_OPERAND(node, 1),
                              fallback);
        }
        bool inner = false;
        tree updated = attach_guard_fallback(else_arm, fallback, inner);
        if (inner) {
            attached = true;
            return build3_loc(at(node),
                              COND_EXPR,
                              void_type_node,
                              TREE_OPERAND(node, 0),
                              TREE_OPERAND(node, 1),
                              updated);
        }
    }
    return node;
}

tree returned_expression(tree body, bool &valid, unsigned &returns) {
    if (!body)
        return NULL_TREE;
    if (TREE_CODE(body) == BIND_EXPR) {
        if (BIND_EXPR_VARS(body))
            valid = false;
        return returned_expression(BIND_EXPR_BODY(body), valid, returns);
    }
    if (TREE_CODE(body) == STATEMENT_LIST) {
        if (valid) {
            std::vector<tree> items;
            for (auto it = tsi_start(body); !tsi_end_p(it); tsi_next(&it))
                if (!empty_switch_stmt(tsi_stmt(it)))
                    items.push_back(tsi_stmt(it));
            if (items.size() > 1) {
                tree combined = items.back();
                bool folded = true;
                for (size_t i = items.size(); folded && i > 1; --i) {
                    bool attached = false;
                    combined = attach_guard_fallback(items[i - 2], combined, attached);
                    folded = attached;
                }
                if (folded)
                    return returned_expression(combined, valid, returns);
            }
        }
        tree result = NULL_TREE;
        for (auto it = tsi_start(body); !tsi_end_p(it); tsi_next(&it)) {
            tree found = returned_expression(tsi_stmt(it), valid, returns);
            if (found)
                result = found;
        }
        return result;
    }
    if (TREE_CODE(body) == RETURN_EXPR) {
        ++returns;
        tree expr = TREE_OPERAND(body, 0);
        if (expr && (TREE_CODE(expr) == MODIFY_EXPR || TREE_CODE(expr) == INIT_EXPR))
            expr = TREE_OPERAND(expr, 1);
        return expr;
    }
    if (TREE_CODE(body) == COND_EXPR && TREE_TYPE(body) == void_type_node) {
        unsigned yes_returns = 0, no_returns = 0;
        tree yes = returned_expression(TREE_OPERAND(body, 1), valid, yes_returns);
        tree no = returned_expression(TREE_OPERAND(body, 2), valid, no_returns);
        if (!yes || !no || yes_returns != 1 || no_returns != 1) {
            valid = false;
            return NULL_TREE;
        }
        ++returns;
        return build3(COND_EXPR, TREE_TYPE(yes), TREE_OPERAND(body, 0), yes, no);
    }
    if (!(TREE_CODE(body) == NOP_EXPR && TREE_TYPE(body) == void_type_node))
        valid = false;
    return NULL_TREE;
}

bool quantum_return_is_pure(tree value) {
    if (!value)
        return true;
    if (DECL_P(value))
        return TREE_CODE(value) == PARM_DECL ||
               (TREE_CODE(value) == VAR_DECL && !TREE_THIS_VOLATILE(value));
    if (CONSTANT_CLASS_P(value) || TYPE_P(value))
        return true;
    if (TREE_CODE(value) == COMPOUND_EXPR && gcc_quantum_sanitizer_guard(TREE_OPERAND(value, 0)))
        return quantum_return_is_pure(TREE_OPERAND(value, 1));
    // Taking a string literal's immutable object address has no CPU effect.
    // The checked string adapter resolves its extent at the caller; this does
    // not permit escaping a quantum object's address to an ordinary C call.
    if (TREE_CODE(value) == ADDR_EXPR && TREE_CODE(strip(TREE_OPERAND(value, 0))) == STRING_CST)
        return true;
    if (TREE_CODE(value) == CALL_EXPR) {
        if (!quantum_function(get_callee_fndecl(value)) &&
            !standard_memory_compare(get_callee_fndecl(value)) &&
            !standard_string_length(get_callee_fndecl(value)) &&
            !standard_string_span(get_callee_fndecl(value)) &&
            standard_string_search(get_callee_fndecl(value)).empty() &&
            standard_ctype(value).empty() &&
            standard_float_math(get_callee_fndecl(value), call_expr_nargs(value)).empty())
            return false;
        for (int i = 0; i < call_expr_nargs(value); ++i)
            if (!quantum_return_is_pure(CALL_EXPR_ARG(value, i)))
                return false;
        return true;
    }
    if (!EXPR_P(value) || TREE_CODE(value) == MODIFY_EXPR || TREE_CODE(value) == INIT_EXPR ||
        TREE_CODE(value) == COMPOUND_EXPR || TREE_CODE(value) == ADDR_EXPR ||
        TREE_CODE(value) == PREINCREMENT_EXPR || TREE_CODE(value) == POSTINCREMENT_EXPR ||
        TREE_CODE(value) == PREDECREMENT_EXPR || TREE_CODE(value) == POSTDECREMENT_EXPR)
        return false;
    for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
        if (!quantum_return_is_pure(TREE_OPERAND(value, i)))
            return false;
    return true;
}

bool initializer_consumes_borrow(tree value) {
    if (!value)
        return false;
    value = strip(value);
    if (TREE_CODE(value) == PARM_DECL && lookup_attribute("cket_quant", DECL_ATTRIBUTES(value)) &&
        (!TREE_TYPE(value) || TREE_CODE(TREE_TYPE(value)) != POINTER_TYPE))
        return true;
    if (TREE_CODE(value) == INDIRECT_REF || TREE_CODE(value) == ARRAY_REF) {
        tree base = TREE_OPERAND(value, 0);
        auto borrowed_parameter = [](tree *node, int *walk, void *) -> tree {
            if (TREE_CODE(*node) == PARM_DECL &&
                lookup_attribute("cket_quant", DECL_ATTRIBUTES(*node)))
                return *node;
            if (DECL_P(*node) || TYPE_P(*node))
                *walk = 0;
            return NULL_TREE;
        };
        if (walk_tree(&base, borrowed_parameter, nullptr, nullptr))
            return true;
    }
    if (TREE_CODE(value) == CONSTRUCTOR) {
        unsigned i;
        tree index, element;
        FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(value), i, index, element)
        if (initializer_consumes_borrow(element))
            return true;
        (void)index;
    }
    return false;
}

tree *terminal_return_slot(tree *body) {
    while (*body && TREE_CODE(*body) == BIND_EXPR)
        body = &BIND_EXPR_BODY(*body);
    if (*body && TREE_CODE(*body) == STATEMENT_LIST) {
        for (auto it = tsi_last(*body); !tsi_end_p(it); tsi_prev(&it)) {
            if (!empty_switch_stmt(tsi_stmt(it))) {
                tree *slot = tsi_stmt_ptr(it);
                while (*slot && TREE_CODE(*slot) == BIND_EXPR)
                    slot = &BIND_EXPR_BODY(*slot);
                return *slot && TREE_CODE(*slot) == RETURN_EXPR ? slot : nullptr;
            }
        }
        return nullptr;
    }
    return *body && TREE_CODE(*body) == RETURN_EXPR ? body : nullptr;
}

void capture_quantum_function(tree fn) {
    auto prior = classical_function_references.find(function_symbol(fn));
    if (prior != classical_function_references.end()) {
        error_at(
            prior->second,
            "|c>: quantum function was used through a classical declaration before its definition");
        inform(at(fn), "|c>: quantum definition requires checked calls with quantum arguments");
    }
    if (lookup_attribute("constructor", DECL_ATTRIBUTES(fn)) ||
        lookup_attribute("destructor", DECL_ATTRIBUTES(fn))) {
        error_at(at(fn), "|c>: quantum templates cannot be classical constructors or destructors");
        return;
    }
    if (name_of(fn) == "main") {
        error_at(
            at(fn),
            "|c>: main must have a classical C return; declare quant storage inside it and measure explicitly");
        return;
    }
    tree result = TREE_TYPE(TREE_TYPE(fn)), body = expand_structured_switches(DECL_SAVED_TREE(fn));
    DECL_SAVED_TREE(fn) = body;
    bool quantum_result =
        lookup_attribute("cket_quant", DECL_ATTRIBUTES(fn)) && result != void_type_node;
    if (result != void_type_node && !quantum_result) {
        error_at(
            at(fn),
            "|c>: a function returning an unmeasured quantum expression must declare a quant result");
        return;
    }
    bool owned_result = false;
    if (quantum_result) {
        auto find_forbidden_effect = [](tree *n, int *w, void *) -> tree {
            std::string eff = intrinsic(*n);
            if (eff == "measure" || eff == "reset" || eff == "unsupported_measurement" ||
                eff == "reset_arg" || eff == "reset_product" || eff == "reset_product_arg")
                return *n;
            if (DECL_P(*n) || TYPE_P(*n))
                *w = 0;
            return NULL_TREE;
        };
        tree probe_eff = body;
        if (walk_tree(&probe_eff, find_forbidden_effect, nullptr, nullptr)) {
            error_at(
                at(fn),
                "|c>: quantum value functions cannot contain measurements or resets; observe after returning");
            return;
        }
        bool valid = true;
        unsigned returns = 0;
        tree expr = returned_expression(body, valid, returns);
        if (!valid || returns != 1 || !expr || !quantum_return_is_pure(expr) ||
            TREE_CODE(result) == RECORD_TYPE || TREE_CODE(result) == UNION_TYPE) {
            tree copy = body;
            tree *slot = terminal_return_slot(&copy);
            if (slot && returns >= 1) {
                expr = TREE_OPERAND(*slot, 0);
                if (expr && (TREE_CODE(expr) == MODIFY_EXPR || TREE_CODE(expr) == INIT_EXPR))
                    expr = TREE_OPERAND(expr, 1);
                owned_result =
                    expr && (supported_quantum_scalar(result) || TREE_CODE(result) == RECORD_TYPE ||
                             TREE_CODE(result) == UNION_TYPE);
            }
        }
        bool borrow_consumed = expr && initializer_consumes_borrow(strip(expr));
        if (owned_result) {
            auto check_returns = [](tree *node, int *walk, void *data) -> tree {
                if (TREE_CODE(*node) == RETURN_EXPR) {
                    tree ret = TREE_OPERAND(*node, 0);
                    if (ret && (TREE_CODE(ret) == MODIFY_EXPR || TREE_CODE(ret) == INIT_EXPR))
                        ret = TREE_OPERAND(ret, 1);
                    if (!ret || initializer_consumes_borrow(strip(ret))) {
                        *static_cast<bool *>(data) = true;
                        return *node;
                    }
                }
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            tree probe = body;
            walk_tree(&probe, check_returns, &borrow_consumed, nullptr);
        }
        if ((!valid && !owned_result) || (!owned_result && returns != 1) || !expr ||
            (!owned_result && !quantum_return_is_pure(expr))) {
            error_at(
                at(fn),
                "|c>: quantum value functions currently require one pure return expression; statement bodies use void procedures");
            return;
        }
        if (borrow_consumed) {
            error_at(
                at(fn),
                "|c>: returning a borrowed quantum parameter directly would ambiguously copy or consume it; compute an expression instead");
            return;
        }
    }
    quantum_functions[name_of(fn)] = {fn, body, quantum_result, owned_result};
    // Checked direct calls expand the saved template. Any remaining CPU entry
    // (including a foreign/dynamic lookup) must fail rather than return a fake
    // classical result without executing the quantum operations.
    tree reject = build_fn_decl(
        "__cket_reject_quantum_entry",
        build_function_type(void_type_node, tree_cons(NULL_TREE, void_type_node, NULL_TREE)));
    TREE_PUBLIC(reject) = DECL_EXTERNAL(reject) = DECL_ARTIFICIAL(reject) = 1;
    tree zero_result = TREE_CODE(result) == RECORD_TYPE ? build_constructor(result, nullptr)
                                                        : build_zero_cst(result);
    tree operand = result == void_type_node
                       ? NULL_TREE
                       : build2(MODIFY_EXPR, result, DECL_RESULT(fn), zero_result);
    tree entry = alloc_stmt_list();
    append(&entry, build_call_expr_loc(at(fn), reject, 0));
    append(&entry, build1(RETURN_EXPR, void_type_node, operand));
    DECL_SAVED_TREE(fn) = entry;
}

tree modified_value_parameter(tree *node, int *walk, void *data) {
    tree parameter = static_cast<tree>(data), value = *node;
    auto code = TREE_CODE(value);
    if (code == DECL_EXPR) {
        *walk = 0;
        tree initial = DECL_INITIAL(DECL_EXPR_DECL(value));
        return initial ? walk_tree(&initial, modified_value_parameter, data, nullptr) : NULL_TREE;
    }
    if ((code == MODIFY_EXPR || code == INIT_EXPR || code == PREINCREMENT_EXPR ||
         code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR ||
         code == ADDR_EXPR) &&
        references_storage(TREE_OPERAND(value, 0), parameter))
        return value;
    if (DECL_P(value) || TYPE_P(value))
        *walk = 0;
    return NULL_TREE;
}

bool procedure_has_return(tree body) {
    auto inspect = [](tree *node, int *walk, void *) -> tree {
        if (TREE_CODE(*node) == RETURN_EXPR)
            return *node;
        if (DECL_P(*node) || TYPE_P(*node))
            *walk = 0;
        return NULL_TREE;
    };
    return body && walk_tree(&body, inspect, nullptr, nullptr);
}

// An expanded procedure must finish its lexical cleanup before the caller
// continues. A CPU flag transports structured early exits without a jump past
// that cleanup or a return from the caller. No quantum predicate is observed.
tree private_cpu_branch(tree condition, tree statement) {
    tree branch = build3_loc(at(statement),
                             COND_EXPR,
                             void_type_node,
                             condition,
                             statement,
                             build_empty_stmt(at(statement)));
    procedure_cpu_branches.insert(branch);
    return branch;
}

bool rewrite_procedure_returns(tree *slot, tree active, unsigned depth = 0) {
    tree value = *slot;
    if (!value || DECL_P(value) || TYPE_P(value))
        return false;
    if (depth > 128) {
        error_at(at(value), "|c>: procedure return analysis exceeds 128 nested statements");
        return false;
    }
    auto code = TREE_CODE(value);
    auto guard = [active](tree statement) { return private_cpu_branch(active, statement); };
    if (code == RETURN_EXPR && !TREE_OPERAND(value, 0)) {
        *slot = build2_loc(at(value), MODIFY_EXPR, boolean_type_node, active, boolean_false_node);
        return true;
    }
    if (code == BIND_EXPR)
        return rewrite_procedure_returns(&BIND_EXPR_BODY(value), active, depth + 1);
    if (code == STATEMENT_LIST) {
        bool exits = false;
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it)) {
            tree *statement = tsi_stmt_ptr(it);
            bool current = rewrite_procedure_returns(statement, active, depth + 1);
            if (exits)
                *statement = guard(*statement);
            exits |= current;
        }
        return exits;
    }
    if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
        bool first = rewrite_procedure_returns(&TREE_OPERAND(value, 1), active, depth + 1);
        bool second = rewrite_procedure_returns(&TREE_OPERAND(value, 2), active, depth + 1);
        if ((first || second) && has_quantum(TREE_OPERAND(value, 0)))
            error_at(at(value),
                     "|c>: an early procedure return cannot depend on unmeasured quantum control");
        else if ((first || second) && quantum_pure_expression(TREE_OPERAND(value, 0)))
            procedure_cpu_branches.insert(value);
        return first || second;
    }
    if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT) {
        tree *body = code == WHILE_STMT ? &WHILE_BODY(value)
                     : code == DO_STMT  ? &DO_BODY(value)
                                        : &FOR_BODY(value);
        if (!rewrite_procedure_returns(body, active, depth + 1))
            return false;
        tree *condition = code == WHILE_STMT ? &WHILE_COND(value)
                          : code == DO_STMT  ? &DO_COND(value)
                                             : &FOR_COND(value);
        *condition = build2_loc(at(value),
                                TRUTH_ANDIF_EXPR,
                                boolean_type_node,
                                active,
                                *condition ? fold_convert(boolean_type_node, *condition)
                                           : boolean_true_node);
        // C does not execute the for increment after returning from its body.
        if (code == FOR_STMT && FOR_EXPR(value))
            FOR_EXPR(value) = guard(FOR_EXPR(value));
        return true;
    }
    // Switches and arbitrary jumps still require their own lifetime analysis.
    // Leave any return there for the explicit unsupported-flow diagnostic.
    return false;
}

tree expand_cpu_procedure_returns(tree body, location_t location) {
    if (!procedure_has_return(body))
        return body;
    tree active = build_decl(
        location, VAR_DECL, get_identifier("__cket_procedure_active"), boolean_type_node);
    DECL_CONTEXT(active) = active_function;
    DECL_ARTIFICIAL(active) = 1;
    DECL_INITIAL(active) = boolean_true_node;
    procedure_cpu_flags.insert(active);
    rewrite_procedure_returns(&body, active);
    tree list = alloc_stmt_list();
    append(&list, build1_loc(location, DECL_EXPR, void_type_node, active));
    append(&list, body);
    return build3(BIND_EXPR, void_type_node, active, list, NULL_TREE);
}

// Nested loops own their jumps. A switch owns break but not continue;
// transporting a continue through a switch still needs separate CFG analysis.
unsigned target_loop_jumps(tree body) {
    unsigned found = 0;
    auto inspect = [](tree *node, int *walk, void *data) -> tree {
        auto &found = *static_cast<unsigned *>(data);
        auto code = TREE_CODE(*node);
        if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT || DECL_P(*node) ||
            TYPE_P(*node))
            *walk = 0;
        else if (code == BREAK_STMT)
            found |= 1;
        else if (code == CONTINUE_STMT)
            found |= 2;
        else if (code == SWITCH_STMT) {
            auto crossing = [](tree *node, int *walk, void *) -> tree {
                auto code = TREE_CODE(*node);
                if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT || DECL_P(*node) ||
                    TYPE_P(*node))
                    *walk = 0;
                return code == CONTINUE_STMT ? *node : NULL_TREE;
            };
            tree value = *node;
            if (walk_tree_without_duplicates(&value, crossing, nullptr))
                found |= 4;
            *walk = 0;
        }
        return NULL_TREE;
    };
    walk_tree_without_duplicates(&body, inspect, &found);
    return found;
}

bool rewrite_loop_jumps(tree *slot, tree running, tree iteration, unsigned depth = 0) {
    tree value = *slot;
    if (!value || DECL_P(value) || TYPE_P(value))
        return false;
    if (depth > 128) {
        error_at(at(value), "|c>: loop jump analysis exceeds 128 nested statements");
        return false;
    }
    auto code = TREE_CODE(value);
    if (code == BREAK_STMT || code == CONTINUE_STMT) {
        tree list = alloc_stmt_list();
        append(
            &list,
            build2_loc(at(value), MODIFY_EXPR, boolean_type_node, iteration, boolean_false_node));
        if (code == BREAK_STMT)
            append(
                &list,
                build2_loc(at(value), MODIFY_EXPR, boolean_type_node, running, boolean_false_node));
        *slot = list;
        return true;
    }
    if (code == BIND_EXPR)
        return rewrite_loop_jumps(&BIND_EXPR_BODY(value), running, iteration, depth + 1);
    if (code == STATEMENT_LIST) {
        bool jumps = false;
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it)) {
            tree *statement = tsi_stmt_ptr(it);
            bool current = rewrite_loop_jumps(statement, running, iteration, depth + 1);
            if (jumps)
                *statement = private_cpu_branch(iteration, *statement);
            jumps |= current;
        }
        return jumps;
    }
    if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
        bool first = rewrite_loop_jumps(&TREE_OPERAND(value, 1), running, iteration, depth + 1);
        bool second = rewrite_loop_jumps(&TREE_OPERAND(value, 2), running, iteration, depth + 1);
        if ((first || second) && has_quantum(TREE_OPERAND(value, 0)))
            error_at(at(value), "|c>: a loop jump cannot depend on unmeasured quantum control");
        else if ((first || second) && quantum_pure_expression(TREE_OPERAND(value, 0)))
            procedure_cpu_branches.insert(value);
        return first || second;
    }
    return false;
}

tree expand_cpu_loop_jumps(tree body) {
    struct Pass {
        void visit(tree *slot, bool coherent) {
            tree value = *slot;
            if (!value || DECL_P(value) || TYPE_P(value))
                return;
            auto code = TREE_CODE(value);
            if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
                bool nested = coherent || has_quantum(TREE_OPERAND(value, 0));
                visit(&TREE_OPERAND(value, 1), nested);
                visit(&TREE_OPERAND(value, 2), nested);
                return;
            }
            if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT) {
                tree *loop_body = code == WHILE_STMT ? &WHILE_BODY(value)
                                  : code == DO_STMT  ? &DO_BODY(value)
                                                     : &FOR_BODY(value);
                visit(loop_body, coherent);
                auto effect = [](tree *node, int *walk, void *) -> tree {
                    std::string kind = intrinsic(*node);
                    if (quantum_native_memory.count(*node) ||
                        (!kind.empty() && kind.compare(0, 6, "ctype:") != 0))
                        return *node;
                    if (DECL_P(*node) || TYPE_P(*node))
                        *walk = 0;
                    return NULL_TREE;
                };
                tree probe = *loop_body;
                if (!coherent && !has_quantum(value) &&
                    !walk_tree_without_duplicates(&probe, effect, nullptr))
                    return;
                unsigned jumps = target_loop_jumps(*loop_body);
                if (jumps & 4) {
                    error_at(at(value),
                             "|c>: loop continue through switch needs CFG lifetime analysis");
                    return;
                }
                if (!jumps)
                    return;
                auto flag = [value](const char *name) {
                    tree decl =
                        build_decl(at(value), VAR_DECL, get_identifier(name), boolean_type_node);
                    DECL_CONTEXT(decl) = active_function;
                    DECL_ARTIFICIAL(decl) = 1;
                    DECL_INITIAL(decl) = boolean_true_node;
                    procedure_cpu_flags.insert(decl);
                    return decl;
                };
                tree running = flag("__cket_loop_active"),
                     iteration = flag("__cket_iteration_active");
                rewrite_loop_jumps(loop_body, running, iteration);
                tree statements = alloc_stmt_list();
                append(&statements, build1_loc(at(value), DECL_EXPR, void_type_node, iteration));
                append(&statements, *loop_body);
                *loop_body = build3(BIND_EXPR, void_type_node, iteration, statements, NULL_TREE);
                tree *condition = code == WHILE_STMT ? &WHILE_COND(value)
                                  : code == DO_STMT  ? &DO_COND(value)
                                                     : &FOR_COND(value);
                *condition = build2_loc(at(value),
                                        TRUTH_ANDIF_EXPR,
                                        boolean_type_node,
                                        running,
                                        *condition ? fold_convert(boolean_type_node, *condition)
                                                   : boolean_true_node);
                if (code == FOR_STMT && FOR_EXPR(value))
                    FOR_EXPR(value) = private_cpu_branch(running, FOR_EXPR(value));
                statements = alloc_stmt_list();
                append(&statements, build1_loc(at(value), DECL_EXPR, void_type_node, running));
                append(&statements, value);
                *slot = build3(BIND_EXPR, void_type_node, running, statements, NULL_TREE);
                return;
            }

            struct Children {
                Pass *self;
                bool coherent, first = true;
            } children{this, coherent};

            auto descend = [](tree *node, int *walk, void *data) -> tree {
                auto &state = *static_cast<Children *>(data);
                if (state.first)
                    state.first = false;
                else {
                    state.self->visit(node, state.coherent);
                    *walk = 0;
                }
                return NULL_TREE;
            };
            walk_tree(slot, descend, &children, nullptr);
        }
    } pass;

    pass.visit(&body, false);
    return body;
}

tree expand_static_for_block(tree block);
tree expand_static_loop_pair(tree decl_stmt, tree loop);

bool function_is_variadic(tree fn_type) {
    if (!fn_type || !TYPE_ARG_TYPES(fn_type))
        return false;
    tree last = NULL_TREE;
    for (tree t = TYPE_ARG_TYPES(fn_type); t; t = TREE_CHAIN(t))
        last = t;
    return !last || TREE_VALUE(last) != void_type_node;
}

bool stmt_always_returns(tree node) {
    if (!node)
        return false;
    if (TREE_CODE(node) == RETURN_EXPR)
        return true;
    if (TREE_CODE(node) == BIND_EXPR)
        return stmt_always_returns(BIND_EXPR_BODY(node));
    if (TREE_CODE(node) == STATEMENT_LIST) {
        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
            if (stmt_always_returns(tsi_stmt(it)))
                return true;
    }
    return false;
}

tree prune_constant_branches(tree node) {
    if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
        return node;
    auto code = TREE_CODE(node);
    if (code == BIND_EXPR) {
        BIND_EXPR_BODY(node) = prune_constant_branches(BIND_EXPR_BODY(node));
        return node;
    }
    if (code == STATEMENT_LIST) {
        tree out = alloc_stmt_list();
        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it)) {
            tree s = prune_constant_branches(tsi_stmt(it));
            append(&out, s);
            if (stmt_always_returns(s))
                break;
        }
        return out;
    }
    if (code == COND_EXPR) {
        tree c = strip(fold(TREE_OPERAND(node, 0)));
        if (c && TREE_CODE(c) == INTEGER_CST)
            return prune_constant_branches(TREE_OPERAND(node, integer_zerop(c) ? 2 : 1));
        TREE_OPERAND(node, 1) = prune_constant_branches(TREE_OPERAND(node, 1));
        TREE_OPERAND(node, 2) = prune_constant_branches(TREE_OPERAND(node, 2));
        return node;
    }
    if (EXPR_P(node))
        for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
            TREE_OPERAND(node, i) = prune_constant_branches(TREE_OPERAND(node, i));
    return node;
}

tree hoist_subexpr_statements(tree expr, tree *stmt_list) {
    auto walk_hoist = [stmt_list](auto &self, tree node) -> tree {
        if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
            return node;
        auto code = TREE_CODE(node);
        if (code == STATEMENT_LIST || code == BIND_EXPR || code == SWITCH_STMT ||
            code == FOR_STMT || code == WHILE_STMT || code == DO_STMT ||
            (code == COND_EXPR && TREE_TYPE(node) == void_type_node))
            return node;
        if (code == COND_EXPR) {
            TREE_OPERAND(node, 0) = self(self, TREE_OPERAND(node, 0));
            return node;
        }
        if (code == COMPOUND_EXPR) {
            tree op0 = TREE_OPERAND(node, 0), op1 = TREE_OPERAND(node, 1);
            bool stmt_prefix = quantum_owned_subexprs.count(op0) ||
                               TREE_CODE(op0) == STATEMENT_LIST || TREE_CODE(op0) == BIND_EXPR;
            if (stmt_prefix) {
                op0 = self(self, op0);
                append(stmt_list, op0);
                return self(self, op1);
            }
        }
        if (EXPR_P(node))
            for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
                TREE_OPERAND(node, i) = self(self, TREE_OPERAND(node, i));
        return node;
    };
    return walk_hoist(walk_hoist, expr);
}

tree instantiate_quantum_call(tree call, tree destination = NULL_TREE, bool declaration = true) {
    tree fn = get_callee_fndecl(call);
    auto found = quantum_functions.find(name_of(fn));
    if (found == quantum_functions.end()) {
        error_at(
            at(call),
            "|c>: quantum function definition must be available before use in this translation unit");
        return call;
    }
    std::string fn_name = name_of(fn);
    if (expanding_functions[fn_name] >= 16) {
        error_at(at(call),
                 "|c>: recursive quantum composition requires a proven finite expansion bound");
        return call;
    }

    struct ExpansionGuard {
        std::string key;

        ExpansionGuard(std::string k) : key(std::move(k)) {
            ++expanding_functions[key];
        }

        ~ExpansionGuard() {
            auto it = expanding_functions.find(key);
            if (it != expanding_functions.end()) {
                if (it->second <= 1)
                    expanding_functions.erase(it);
                else
                    --it->second;
            }
        }
    } expansion_guard(fn_name);

    auto &function = found->second;
    bool subexpr_mode = false;
    if (function.owned_result && !destination) {
        if (!supported_quantum_scalar(TREE_TYPE(call))) {
            error_at(at(call),
                     "|c>: owned quantum function results require a new scalar quant initializer");
            return call;
        }
        std::string tname = "__cket_owned_ret_" + std::to_string(auto_clean_zeros.size());
        tree temp = build_decl(
            at(call),
            VAR_DECL,
            get_identifier(tname.c_str()),
            build_qualified_type(TYPE_MAIN_VARIANT(TREE_TYPE(call)), TYPE_QUAL_VOLATILE));
        DECL_CONTEXT(temp) = active_function;
        DECL_ATTRIBUTES(temp) = tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
        DECL_ARTIFICIAL(temp) = TREE_THIS_VOLATILE(temp) = TREE_SIDE_EFFECTS(temp) = 1;
        auto_clean_zeros.insert(temp);
        DECL_CHAIN(temp) = cpu_patch_locals;
        cpu_patch_locals = temp;
        destination = temp;
        declaration = true;
        subexpr_mode = true;
    }
    auto previous_readonly = readonly_quantum_borrows;
    auto previous_pointer_aliases = quantum_pointer_aliases;
    auto previous_heap_borrows = quantum_heap_borrows;
    std::map<tree, tree> bindings;
    std::set<tree> borrowed;
    std::set<tree> mutable_borrowed;
    auto borrow_storage = [&borrowed, &mutable_borrowed](tree storage, bool mutates) {
        bool conflict = borrowed.count(storage) && (mutates || mutable_borrowed.count(storage));
        borrowed.insert(storage);
        if (mutates)
            mutable_borrowed.insert(storage);
        return !conflict;
    };
    tree prefix = alloc_stmt_list();
    tree argument_locals = NULL_TREE;
    unsigned index = 0;
    bool valid = true;
    bool variadic = function_is_variadic(TREE_TYPE(function.decl));
    std::vector<tree> varargs;
    std::vector<std::pair<tree, bool>> heap_arguments;
    for (tree param = DECL_ARGUMENTS(function.decl); param; param = DECL_CHAIN(param), ++index) {
        if (index >= (unsigned)call_expr_nargs(call)) {
            valid = false;
            break;
        }
        tree argument = CALL_EXPR_ARG(call, index);
        if (lookup_attribute("cket_quant", DECL_ATTRIBUTES(param)) &&
            TREE_CODE(TREE_TYPE(param)) == POINTER_TYPE) {
            tree heap_type = NULL_TREE;
            bool heap_readonly = false;
            if (heap_pointer(argument, heap_type, heap_readonly)) {
                tree expected = TREE_TYPE(TREE_TYPE(param));
                if (TYPE_MAIN_VARIANT(heap_type) != TYPE_MAIN_VARIANT(expected) ||
                    (heap_readonly && !TYPE_READONLY(expected)) ||
                    !quantum_pure_expression(argument)) {
                    error_at(
                        at(call),
                        "|c>: heap parameter requires a pure compatible pointer and preserved const borrow");
                    valid = false;
                    break;
                }
                bool mutates =
                    (!function.result || function.owned_result) && !TYPE_READONLY(expected);
                tree saved = fold_convert(TREE_TYPE(param), save_expr(argument));
                for (const auto &prior : heap_arguments)
                    if (mutates || prior.second)
                        append(&prefix,
                               heap_runtime_call("__cket_heap_borrow_check",
                                                 void_type_node,
                                                 {prior.first, saved},
                                                 {const_ptr_type_node, const_ptr_type_node},
                                                 at(call)));
                heap_arguments.emplace_back(saved, mutates);
                quantum_heap_borrows.insert(saved);
                bindings[param] = saved;
                continue;
            }
            QuantumReference reference;
            if (!resolve_quantum_reference(argument, reference) ||
                TYPE_MAIN_VARIANT(TREE_TYPE(TREE_TYPE(param))) !=
                    TYPE_MAIN_VARIANT(reference.element_type) ||
                (TYPE_READONLY(reference.element_type) &&
                 !TYPE_READONLY(TREE_TYPE(TREE_TYPE(param))))) {
                error_at(
                    at(call),
                    "|c>: quantum pointer parameter requires a checked borrow of compatible quantum storage");
                valid = false;
                break;
            }
            if (!function.result || function.owned_result)
                for (size_t i = (size_t)reference.offset * reference.leaves_per_element;
                     i < reference.elements.size();
                     ++i)
                    if (!borrow_storage(reference.elements[i],
                                        !TYPE_READONLY(TREE_TYPE(TREE_TYPE(param))))) {
                        error_at(
                            at(call),
                            "|c>: mutable quantum pointer parameters cannot overlap other borrowed storage");
                        valid = false;
                    }
            for (size_t i = (size_t)reference.offset * reference.leaves_per_element;
                 i < reference.elements.size();
                 ++i) {
                tree storage = reference.elements[i];
                if ((!function.result || function.owned_result) &&
                    !TYPE_READONLY(TREE_TYPE(TREE_TYPE(param))) &&
                    (readonly_quantum_borrows.count(storage) ||
                     TYPE_READONLY(TREE_TYPE(storage)))) {
                    error_at(
                        at(call),
                        "|c>: read-only quantum borrow cannot be passed to a mutable parameter");
                    valid = false;
                }
                if (TYPE_READONLY(TREE_TYPE(TREE_TYPE(param))))
                    readonly_quantum_borrows.insert(storage);
            }
            reference.element_type = TREE_TYPE(TREE_TYPE(param));
            reference.address = argument;
            tree marker = build_decl(
                at(call), VAR_DECL, get_identifier("__cket_reference"), TREE_TYPE(param));
            DECL_CONTEXT(marker) = active_function;
            quantum_references[marker] = reference;
            bindings[param] = marker;
        } else if (quantum(param)) {
            tree storage = strip(argument);
            if (!quantum(storage) && TYPE_READONLY(TREE_TYPE(param)) &&
                supported_quantum_scalar(TREE_TYPE(param))) {
                tree eval = hoist_subexpr_statements(expand_quantum_program(argument), &prefix);
                std::string aname = "__cket_qarg_" + std::to_string(auto_clean_zeros.size());
                tree arg_temp = build_decl(
                    at(call),
                    VAR_DECL,
                    get_identifier(aname.c_str()),
                    build_qualified_type(TYPE_MAIN_VARIANT(TREE_TYPE(param)), TYPE_QUAL_VOLATILE));
                DECL_CONTEXT(arg_temp) = active_function;
                DECL_ATTRIBUTES(arg_temp) =
                    tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
                DECL_ARTIFICIAL(arg_temp) = TREE_THIS_VOLATILE(arg_temp) =
                    TREE_SIDE_EFFECTS(arg_temp) = 1;
                DECL_INITIAL(arg_temp) = fold_convert(TREE_TYPE(arg_temp), eval);
                auto_clean_zeros.insert(arg_temp);
                DECL_CHAIN(arg_temp) = cpu_patch_locals;
                cpu_patch_locals = arg_temp;
                append(&prefix,
                       expand_quantum_program(
                           build1_loc(at(call), DECL_EXPR, void_type_node, arg_temp)));
                storage = arg_temp;
            }
            if (!quantum(storage) ||
                TYPE_MAIN_VARIANT(TREE_TYPE(param)) != TYPE_MAIN_VARIANT(TREE_TYPE(storage))) {
                error_at(
                    at(call),
                    "|c>: quantum argument must borrow storage of the same C type without conversion");
                valid = false;
                break;
            }
            if ((!function.result || function.owned_result) &&
                !borrow_storage(storage, !TYPE_READONLY(TREE_TYPE(param)))) {
                error_at(at(call),
                         "|c>: mutable quantum parameters cannot alias the same register");
                valid = false;
                break;
            }
            if ((!function.result || function.owned_result) && !TYPE_READONLY(TREE_TYPE(param)) &&
                (readonly_quantum_borrows.count(storage) || TYPE_READONLY(TREE_TYPE(storage)))) {
                error_at(at(call),
                         "|c>: read-only quantum borrow cannot be passed to a mutable parameter");
                valid = false;
            }
            if (TYPE_READONLY(TREE_TYPE(param)))
                readonly_quantum_borrows.insert(storage);
            bindings[param] = storage;
        } else {
            if (has_quantum(argument)) {
                error_at(at(call),
                         "|c>: classical parameter cannot implicitly read a quantum argument");
                valid = false;
                break;
            }
            if (TREE_SIDE_EFFECTS(argument) && function.result && !function.owned_result) {
                error_at(at(call), "|c>: quantum value functions require pure classical arguments");
                valid = false;
                break;
            }
            tree body = function.body;
            bool local_value = TREE_THIS_VOLATILE(param) ||
                               walk_tree(&body, modified_value_parameter, param, nullptr);
            if ((!function.result || function.owned_result) && local_value) {
                // A C value parameter is local storage. Mutating it must not
                // update a caller's SAVE_EXPR or turn a literal into an lvalue.
                tree local =
                    build_decl(at(call),
                               VAR_DECL,
                               get_identifier(("__cket_argument_" + name_of(param)).c_str()),
                               TREE_TYPE(param));
                DECL_CONTEXT(local) = active_function;
                DECL_ARTIFICIAL(local) = 1;
                TREE_READONLY(local) = TREE_READONLY(param);
                TREE_THIS_VOLATILE(local) = TREE_THIS_VOLATILE(param);
                TREE_SIDE_EFFECTS(local) = TREE_SIDE_EFFECTS(param);
                DECL_INITIAL(local) = fold_convert(TREE_TYPE(param), argument);
                DECL_CHAIN(local) = argument_locals;
                argument_locals = local;
                bindings[param] = local;
                append(&prefix, build1_loc(at(call), DECL_EXPR, void_type_node, local));
            } else if (TREE_CODE(strip(argument)) == INTEGER_CST)
                bindings[param] = argument;
            else {
                tree saved = save_expr(argument);
                cpu_argument_captures.insert(saved);
                bindings[param] = saved;
                append(&prefix, saved); // Evaluate CPU arguments once, before effects.
            }
        }
    }
    if (variadic && index <= (unsigned)call_expr_nargs(call)) {
        for (; index < (unsigned)call_expr_nargs(call); ++index) {
            tree varg = CALL_EXPR_ARG(call, index);
            varg = hoist_subexpr_statements(expand_quantum_program(varg), &prefix);
            varargs.push_back(varg);
        }
    } else if (index != (unsigned)call_expr_nargs(call))
        valid = false;
    tree result = call;
    if (valid) {
        if (function.result && !function.owned_result) {
            bool pure = true;
            unsigned returns = 0;
            tree expr = returned_expression(function.body, pure, returns);
            result =
                expand_quantum_program(prune_constant_branches(clone_quantum_tree(expr, bindings)));
            if (TREE_CODE(prefix) == STATEMENT_LIST && !tsi_end_p(tsi_start(prefix))) {
                quantum_owned_subexprs.insert(prefix);
                result = build2_loc(at(call), COMPOUND_EXPR, TREE_TYPE(call), prefix, result);
            }
        } else {
            // Borrowed parameters cannot be consumed by local moves/find.
            tree body = function.body;
            auto inspect = [](tree *node, int *walk, void *data) -> tree {
                if (TREE_CODE(*node) == DECL_EXPR) {
                    tree var = DECL_EXPR_DECL(*node), init = strip(DECL_INITIAL(var));
                    if (lookup_attribute("cket_quant", DECL_ATTRIBUTES(var)) &&
                        initializer_consumes_borrow(init))
                        error_at(
                            at(var),
                            "|c>: a borrowed parameter cannot be consumed by an ownership move");
                    if (init && (intrinsic(init) == "find" || intrinsic(init) == "find_known")) {
                        tree source = strip(CALL_EXPR_ARG(init, 0));
                        if (initializer_consumes_borrow(source))
                            error_at(at(var),
                                     "|c>: find cannot consume a borrowed function parameter");
                    }
                }
                if ((intrinsic(*node) == "find" || intrinsic(*node) == "find_known")) {
                    tree source = strip(CALL_EXPR_ARG(*node, 0));
                    if (initializer_consumes_borrow(source))
                        error_at(at(*node),
                                 "|c>: find cannot consume a borrowed function parameter");
                }
                if (!*static_cast<bool *>(data) && TREE_CODE(*node) == RETURN_EXPR &&
                    TREE_OPERAND(*node, 0))
                    error_at(at(*node), "|c>: quantum procedures must return void");
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            walk_tree(&body, inspect, &function.owned_result, nullptr);
            tree expanded = prune_constant_branches(clone_quantum_tree(body, bindings));
            if (variadic) {
                std::set<tree> va_decls;
                auto strip_va_ctrl = [&va_decls](auto &self, tree node) -> tree {
                    if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
                        return node;
                    auto c = TREE_CODE(node);
                    if (c == CALL_EXPR) {
                        tree cf = get_callee_fndecl(node);
                        if (cf && (fndecl_built_in_p(cf, BUILT_IN_VA_START) ||
                                   fndecl_built_in_p(cf, BUILT_IN_VA_END))) {
                            if (call_expr_nargs(node) > 0) {
                                tree a0 = strip(CALL_EXPR_ARG(node, 0));
                                if (TREE_CODE(a0) == ADDR_EXPR)
                                    a0 = strip(TREE_OPERAND(a0, 0));
                                if (TREE_CODE(a0) == VAR_DECL)
                                    va_decls.insert(a0);
                            }
                            return build_empty_stmt(at(node));
                        }
                    }
                    if (c == BIND_EXPR) {
                        tree unrolled = expand_static_for_block(node);
                        if (unrolled)
                            node = unrolled;
                        else
                            BIND_EXPR_BODY(node) = self(self, BIND_EXPR_BODY(node));
                        return node;
                    }
                    if (c == STATEMENT_LIST) {
                        std::vector<tree> items;
                        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
                            items.push_back(tsi_stmt(it));
                        tree out = alloc_stmt_list();
                        for (size_t i = 0; i < items.size(); ++i) {
                            if (i + 1 < items.size() && (TREE_CODE(items[i + 1]) == FOR_STMT ||
                                                         TREE_CODE(items[i + 1]) == WHILE_STMT ||
                                                         TREE_CODE(items[i + 1]) == DO_STMT)) {
                                tree unrolled = expand_static_loop_pair(items[i], items[i + 1]);
                                if (unrolled) {
                                    append(&out, self(self, unrolled));
                                    ++i;
                                    continue;
                                }
                            }
                            append(&out, self(self, items[i]));
                        }
                        return out;
                    }
                    if (EXPR_P(node))
                        for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
                            TREE_OPERAND(node, i) = self(self, TREE_OPERAND(node, i));
                    return node;
                };
                expanded = strip_va_ctrl(strip_va_ctrl, expanded);
                size_t va_pos = 0;
                std::map<tree, tree> va_saves;
                auto replace_va =
                    [&va_decls, &varargs, &va_pos, &va_saves, call](auto &self, tree node) -> tree {
                    if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
                        return node;
                    auto c = TREE_CODE(node);
                    if (c == DECL_EXPR && va_decls.count(DECL_EXPR_DECL(node)))
                        return build_empty_stmt(at(node));
                    if (c == VA_ARG_EXPR) {
                        if (va_pos >= varargs.size()) {
                            error_at(at(call),
                                     "|c>: variadic quantum call reads past provided arguments");
                            return build_zero_cst(TREE_TYPE(node));
                        }
                        return fold_convert(TREE_TYPE(node), varargs[va_pos++]);
                    }
                    if (c == SAVE_EXPR) {
                        auto it = va_saves.find(node);
                        if (it != va_saves.end())
                            return it->second;
                        TREE_OPERAND(node, 0) = self(self, TREE_OPERAND(node, 0));
                        tree inner = TREE_OPERAND(node, 0);
                        tree folded = (inner && TREE_TYPE(inner) &&
                                       (INTEGRAL_TYPE_P(TREE_TYPE(inner)) ||
                                        SCALAR_FLOAT_TYPE_P(TREE_TYPE(inner))) &&
                                       !has_quantum(inner) && quantum_pure_expression(inner))
                                          ? fold(inner)
                                          : inner;
                        tree out =
                            (folded && CONSTANT_CLASS_P(strip(folded))) ? fold(folded) : node;
                        va_saves[node] = out;
                        return out;
                    }
                    if (c == BIND_EXPR) {
                        BIND_EXPR_BODY(node) = self(self, BIND_EXPR_BODY(node));
                        return node;
                    }
                    if (c == STATEMENT_LIST) {
                        tree out = alloc_stmt_list();
                        for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
                            append(&out, self(self, tsi_stmt(it)));
                        return out;
                    }
                    if (EXPR_P(node))
                        for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
                            TREE_OPERAND(node, i) = self(self, TREE_OPERAND(node, i));
                    if (EXPR_P(node) && TREE_TYPE(node) &&
                        (INTEGRAL_TYPE_P(TREE_TYPE(node)) ||
                         SCALAR_FLOAT_TYPE_P(TREE_TYPE(node))) &&
                        !has_quantum(node) && quantum_pure_expression(node))
                        return fold(node);
                    return node;
                };
                expanded = replace_va(replace_va, expanded);
                expanded = prune_constant_branches(expanded);
            }
            tree deferred_destination = NULL_TREE;
            tree *deferred_list = nullptr;
            if (function.owned_result) {
                tree *slot = terminal_return_slot(&expanded);
                tree terminal_stmt = *slot;
                tree term_result = TREE_OPERAND(terminal_stmt, 0);
                if (TREE_CODE(term_result) == MODIFY_EXPR || TREE_CODE(term_result) == INIT_EXPR)
                    term_result = TREE_OPERAND(term_result, 1);
                *slot = build_empty_stmt(at(terminal_stmt));
                bool has_early = procedure_has_return(expanded);
                tree local_owner = strip(term_result);
                if (!local_owner || TREE_CODE(local_owner) != VAR_DECL ||
                    !lookup_attribute("cket_quant", DECL_ATTRIBUTES(local_owner)) ||
                    borrowed.count(local_owner)) {
                    local_owner = NULL_TREE;
                    tree top = expanded;
                    while (top && TREE_CODE(top) == BIND_EXPR) {
                        for (tree v = BIND_EXPR_VARS(top); v; v = DECL_CHAIN(v))
                            if (TREE_CODE(v) == VAR_DECL &&
                                lookup_attribute("cket_quant", DECL_ATTRIBUTES(v))) {
                                local_owner = v;
                                break;
                            }
                        if (local_owner)
                            break;
                        top = BIND_EXPR_BODY(top);
                    }
                }
                auto convert_result = [](tree target_type, tree val) -> tree {
                    return (TREE_CODE(target_type) == RECORD_TYPE ||
                            TREE_CODE(target_type) == UNION_TYPE)
                               ? val
                               : fold_convert(target_type, val);
                };
                if (!declaration && local_owner) {
                    error_at(
                        at(call),
                        "|c>: owned quantum function results require a new scalar quant initializer");
                } else if (!has_early && declaration) {
                    DECL_INITIAL(destination) = convert_result(TREE_TYPE(destination), term_result);
                    *slot = build1(DECL_EXPR, void_type_node, destination);
                } else if (local_owner && declaration) {
                    if (strip(term_result) != local_owner)
                        *slot = build2_loc(at(terminal_stmt),
                                           MODIFY_EXPR,
                                           TREE_TYPE(local_owner),
                                           local_owner,
                                           convert_result(TREE_TYPE(local_owner), term_result));
                    auto rewrite_early = [](tree *node, int *walk, void *data) -> tree {
                        tree owner = static_cast<tree>(data);
                        if (TREE_CODE(*node) == SWITCH_STMT || DECL_P(*node) || TYPE_P(*node)) {
                            *walk = 0;
                            return NULL_TREE;
                        }
                        if (TREE_CODE(*node) == RETURN_EXPR && TREE_OPERAND(*node, 0)) {
                            tree op = TREE_OPERAND(*node, 0);
                            if (TREE_CODE(op) == MODIFY_EXPR || TREE_CODE(op) == INIT_EXPR)
                                op = TREE_OPERAND(op, 1);
                            if (strip(op) == owner) {
                                *node =
                                    build1_loc(at(*node), RETURN_EXPR, void_type_node, NULL_TREE);
                            } else {
                                tree seq = alloc_stmt_list();
                                tree converted = (TREE_CODE(TREE_TYPE(owner)) == RECORD_TYPE ||
                                                  TREE_CODE(TREE_TYPE(owner)) == UNION_TYPE)
                                                     ? op
                                                     : fold_convert(TREE_TYPE(owner), op);
                                append(&seq,
                                       build2_loc(at(*node),
                                                  MODIFY_EXPR,
                                                  TREE_TYPE(owner),
                                                  owner,
                                                  converted));
                                append(
                                    &seq,
                                    build1_loc(at(*node), RETURN_EXPR, void_type_node, NULL_TREE));
                                *node = seq;
                            }
                            *walk = 0;
                        }
                        return NULL_TREE;
                    };
                    walk_tree(&expanded, rewrite_early, local_owner, nullptr);
                    tree *cursor = &expanded;
                    while (TREE_CODE(*cursor) == BIND_EXPR)
                        cursor = &BIND_EXPR_BODY(*cursor);
                    deferred_list = cursor;
                    DECL_INITIAL(destination) = convert_result(TREE_TYPE(destination), local_owner);
                    deferred_destination =
                        build1_loc(at(terminal_stmt), DECL_EXPR, void_type_node, destination);
                } else {
                    *slot = terminal_stmt;
                    if (declaration) {
                        DECL_INITIAL(destination) =
                            (TREE_CODE(TREE_TYPE(destination)) == RECORD_TYPE ||
                             TREE_CODE(TREE_TYPE(destination)) == UNION_TYPE)
                                ? build_constructor(TREE_TYPE(destination), nullptr)
                                : build_zero_cst(TREE_TYPE(destination));
                        append(&prefix,
                               expand_quantum_program(
                                   build1_loc(at(call), DECL_EXPR, void_type_node, destination)));
                    }
                    auto rewrite_all = [](tree *node, int *walk, void *data) -> tree {
                        tree target = static_cast<tree>(data);
                        if (TREE_CODE(*node) == SWITCH_STMT || DECL_P(*node) || TYPE_P(*node)) {
                            *walk = 0;
                            return NULL_TREE;
                        }
                        if (TREE_CODE(*node) == RETURN_EXPR && TREE_OPERAND(*node, 0)) {
                            tree op = TREE_OPERAND(*node, 0);
                            if (TREE_CODE(op) == MODIFY_EXPR || TREE_CODE(op) == INIT_EXPR)
                                op = TREE_OPERAND(op, 1);
                            tree seq = alloc_stmt_list();
                            tree converted = (TREE_CODE(TREE_TYPE(target)) == RECORD_TYPE ||
                                              TREE_CODE(TREE_TYPE(target)) == UNION_TYPE)
                                                 ? op
                                                 : fold_convert(TREE_TYPE(target), op);
                            append(
                                &seq,
                                build2_loc(
                                    at(*node), MODIFY_EXPR, TREE_TYPE(target), target, converted));
                            append(&seq,
                                   build1_loc(at(*node), RETURN_EXPR, void_type_node, NULL_TREE));
                            *node = seq;
                            *walk = 0;
                        }
                        return NULL_TREE;
                    };
                    walk_tree(&expanded, rewrite_all, destination, nullptr);
                }
            }
            tree *terminal_slot = &expanded;
            while (TREE_CODE(*terminal_slot) == BIND_EXPR)
                terminal_slot = &BIND_EXPR_BODY(*terminal_slot);
            tree terminal_body = *terminal_slot;
            if (TREE_CODE(terminal_body) == STATEMENT_LIST) {
                auto last = tsi_last(terminal_body);
                if (!tsi_end_p(last) && TREE_CODE(tsi_stmt(last)) == RETURN_EXPR &&
                    !TREE_OPERAND(tsi_stmt(last), 0))
                    *tsi_stmt_ptr(last) = build_empty_stmt(at(tsi_stmt(last)));
            } else if (TREE_CODE(terminal_body) == RETURN_EXPR && !TREE_OPERAND(terminal_body, 0)) {
                *terminal_slot = build_empty_stmt(at(terminal_body));
            }
            // A final return; ends the procedure, not its caller.
            auto remove_return = [](tree *node, int *walk, void *) -> tree {
                if (TREE_CODE(*node) == RETURN_EXPR) {
                    if (TREE_OPERAND(*node, 0))
                        error_at(at(*node), "|c>: unexpected value in quantum procedure return");
                    *node = build_empty_stmt(at(*node));
                    *walk = 0;
                } else if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            expanded = expand_quantum_program(expanded);
            expanded = expand_cpu_procedure_returns(expanded, at(call));
            if (deferred_destination && deferred_list)
                append(deferred_list, expand_quantum_program(deferred_destination));
            // Returns in unsupported control-flow nodes remain diagnosed.
            auto check_return = [](tree *node, int *walk, void *) -> tree {
                if (TREE_CODE(*node) == RETURN_EXPR)
                    error_at(
                        at(*node),
                        "|c>: early or conditional returns in quantum procedures need control-flow analysis");
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            walk_tree(&expanded, check_return, nullptr, nullptr);
            walk_tree(&expanded, remove_return, nullptr, nullptr);
            auto check_consumption = [](tree *node, int *walk, void *data) -> tree {
                auto &loans = *static_cast<std::set<tree> *>(data);
                if (TREE_CODE(*node) == DECL_EXPR) {
                    tree var = DECL_EXPR_DECL(*node), init = strip(DECL_INITIAL(var));
                    if (quantum(var) && init && loans.count(init))
                        error_at(
                            at(var),
                            "|c>: ownership move cannot consume borrowed quantum storage through an alias");
                }
                if ((intrinsic(*node) == "find" || intrinsic(*node) == "find_known") &&
                    loans.count(strip(CALL_EXPR_ARG(*node, 0))))
                    error_at(at(*node),
                             "|c>: find cannot consume borrowed quantum storage through an alias");
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            walk_tree(&expanded, check_consumption, &borrowed, nullptr);
            append(&prefix, expanded);
            result = prefix;
        }
    } else
        error_at(at(call), "|c>: invalid quantum function arguments");
    if (argument_locals && valid)
        result = build3(BIND_EXPR, void_type_node, argument_locals, result, NULL_TREE);
    if (subexpr_mode && valid) {
        quantum_owned_subexprs.insert(result);
        result = build2_loc(at(call), COMPOUND_EXPR, TREE_TYPE(call), result, destination);
    }
    readonly_quantum_borrows = previous_readonly;
    quantum_pointer_aliases = previous_pointer_aliases;
    quantum_heap_borrows = previous_heap_borrows;
    return result;
}

// Fixed arrays and structures become independently owned scalar registers.
unsigned expanded_product_leaves = 0;

tree classical_product_constructor(tree type, tree value, unsigned &nodes) {
    if (++nodes > 4096) {
        error_at(at(value), "|c>: classical product preparation exceeds 4096 nodes");
        return NULL_TREE;
    }
    if (TREE_CODE(type) != ARRAY_TYPE && TREE_CODE(type) != RECORD_TYPE)
        return value;
    vec<constructor_elt, va_gc> *elements = NULL;
    if (TREE_CODE(type) == ARRAY_TYPE) {
        uint64_t count = tree_to_uhwi(TYPE_MAX_VALUE(TYPE_DOMAIN(type))) + 1;
        for (uint64_t i = 0; i < count; ++i) {
            tree index = size_int(i);
            tree selected = build4(ARRAY_REF, TREE_TYPE(type), value, index, NULL_TREE, NULL_TREE);
            tree child = classical_product_constructor(TREE_TYPE(type), selected, nodes);
            if (!child)
                return NULL_TREE;
            CONSTRUCTOR_APPEND_ELT(elements, index, child);
        }
    } else {
        for (tree field = TYPE_FIELDS(type); field; field = DECL_CHAIN(field))
            if (TREE_CODE(field) == FIELD_DECL) {
                tree selected = build3(COMPONENT_REF, TREE_TYPE(field), value, field, NULL_TREE);
                tree child = classical_product_constructor(TREE_TYPE(field), selected, nodes);
                if (!child)
                    return NULL_TREE;
                CONSTRUCTOR_APPEND_ELT(elements, field, child);
            }
    }
    return build_constructor(type, elements);
}

bool product_path_impl(tree node, tree &root, std::string &path, bool silent);

tree product_leaf_carrier_type(tree type) {
    if (supported_quantum_scalar(type))
        return type;
    if (!INTEGRAL_TYPE_P(type))
        return type;
    unsigned bits = TYPE_PRECISION(type);
    bool uns = TYPE_UNSIGNED(type);
    if (bits <= 8)
        return uns ? unsigned_char_type_node : signed_char_type_node;
    if (bits <= 16)
        return uns ? short_unsigned_type_node : short_integer_type_node;
    if (bits <= 32)
        return uns ? unsigned_type_node : integer_type_node;
    return uns ? long_long_unsigned_type_node : long_long_integer_type_node;
}

tree quantum_product_constructor(tree root, tree type, const std::string &prefix) {
    if (!root || !quantum_products.count(root))
        return NULL_TREE;
    const auto &leaves = quantum_products.at(root);
    if (TREE_CODE(type) != ARRAY_TYPE && TREE_CODE(type) != RECORD_TYPE &&
        TREE_CODE(type) != UNION_TYPE) {
        auto found = leaves.find(prefix);
        return found == leaves.end() ? NULL_TREE : found->second;
    }
    vec<constructor_elt, va_gc> *elements = NULL;
    if (TREE_CODE(type) == ARRAY_TYPE) {
        uint64_t count = 0;
        if (!array_element_count(type, count))
            return NULL_TREE;
        for (uint64_t i = 0; i < count; ++i) {
            tree child = quantum_product_constructor(
                root, TREE_TYPE(type), prefix + "[" + std::to_string(i) + "]");
            if (!child)
                return NULL_TREE;
            CONSTRUCTOR_APPEND_ELT(elements, size_int(i), child);
        }
    } else if (TREE_CODE(type) == RECORD_TYPE) {
        for (tree field = TYPE_FIELDS(type); field; field = DECL_CHAIN(field))
            if (TREE_CODE(field) == FIELD_DECL) {
                if (!DECL_NAME(field))
                    return NULL_TREE;
                tree child = quantum_product_constructor(
                    root, TREE_TYPE(field), prefix + "." + name_of(field));
                if (!child)
                    return NULL_TREE;
                CONSTRUCTOR_APPEND_ELT(elements, field, child);
            }
    } else {
        return NULL_TREE;
    }
    return build_constructor(type, elements);
}

tree constructor_element(tree init, tree key, uint64_t number, bool array) {
    if (!init || TREE_CODE(init) != CONSTRUCTOR)
        return NULL_TREE;
    unsigned i;
    tree index, element, matched = NULL_TREE;
    uint64_t cursor = 0;
    FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(init), i, index, element) {
        if (array) {
            if (index && TREE_CODE(index) == INTEGER_CST && tree_fits_uhwi_p(index)) {
                uint64_t pos = tree_to_uhwi(index);
                if (pos == number)
                    matched = element;
                cursor = pos + 1;
            } else if (index && TREE_CODE(index) == RANGE_EXPR) {
                tree lo = TREE_OPERAND(index, 0), hi = TREE_OPERAND(index, 1);
                if (tree_fits_uhwi_p(lo) && tree_fits_uhwi_p(hi)) {
                    uint64_t l = tree_to_uhwi(lo), h = tree_to_uhwi(hi);
                    if (number >= l && number <= h)
                        matched = element;
                    cursor = h + 1;
                }
            } else if (!index) {
                if (cursor == number)
                    matched = element;
                ++cursor;
            }
        } else {
            if (index == key) {
                matched = element;
                if (key && DECL_FIELD_CONTEXT(key) &&
                    TREE_CODE(DECL_FIELD_CONTEXT(key)) == RECORD_TYPE) {
                    uint64_t ord = 0;
                    for (tree f = TYPE_FIELDS(DECL_FIELD_CONTEXT(key)); f; f = DECL_CHAIN(f))
                        if (TREE_CODE(f) == FIELD_DECL) {
                            if (f == key) {
                                cursor = ord + 1;
                                break;
                            }
                            ++ord;
                        }
                } else
                    ++cursor;
            } else if (index) {
                if (DECL_FIELD_CONTEXT(index) &&
                    TREE_CODE(DECL_FIELD_CONTEXT(index)) == RECORD_TYPE) {
                    uint64_t ord = 0;
                    for (tree f = TYPE_FIELDS(DECL_FIELD_CONTEXT(index)); f; f = DECL_CHAIN(f))
                        if (TREE_CODE(f) == FIELD_DECL) {
                            if (f == index) {
                                cursor = ord + 1;
                                break;
                            }
                            ++ord;
                        }
                }
            } else {
                if (cursor == number)
                    matched = element;
                ++cursor;
            }
        }
    }
    return matched;
}

void product_leaves(
    tree original, tree type, tree init, const std::string &path, tree *list, tree *vars) {
    if (++expanded_product_leaves > 4096) {
        error_at(at(original), "|c>: fixed quantum product expansion exceeds 4096 nodes");
        return;
    }
    if (init && TREE_CODE(strip(init)) == COMPOUND_LITERAL_EXPR) {
        tree cl = COMPOUND_LITERAL_EXPR_DECL(strip(init));
        if (cl && DECL_INITIAL(cl))
            init = DECL_INITIAL(cl);
    }
    if (TREE_CODE(type) == RECORD_TYPE && init && TREE_CODE(init) != CONSTRUCTOR) {
        tree call = strip(init);
        if (call && TREE_CODE(call) == CALL_EXPR &&
            standard_integer_division(get_callee_fndecl(call)) && has_quantum(call))
            init = expand_quantum_program(call);
    }
    if (TREE_CODE(type) == RECORD_TYPE && init && TREE_CODE(init) != CONSTRUCTOR) {
        if (has_quantum(init)) {
            error_at(at(original),
                     "|c>: quantum product preparation cannot implicitly copy quantum storage");
            return;
        }
        tree temporary = build_decl(at(original),
                                    VAR_DECL,
                                    get_identifier("__cket_product_input"),
                                    TYPE_MAIN_VARIANT(type));
        DECL_CONTEXT(temporary) = active_function;
        DECL_INITIAL(temporary) = init;
        DECL_CHAIN(temporary) = *vars;
        *vars = temporary;
        append(list, build1(DECL_EXPR, void_type_node, temporary));
        unsigned nodes = 0;
        init = classical_product_constructor(type, temporary, nodes);
        if (!init)
            return;
    }
    if (TREE_CODE(type) == ARRAY_TYPE) {
        uint64_t count = 0;
        if (!array_element_count(type, count)) {
            error_at(at(original), "|c>: fixed or constant-bound array size required");
            return;
        }
        if (init && TREE_CODE(init) == STRING_CST && INTEGRAL_TYPE_P(TREE_TYPE(type)) &&
            TYPE_PRECISION(TREE_TYPE(type)) == 8) {
            vec<constructor_elt, va_gc> *elts = NULL;
            for (unsigned i = 0; i < (unsigned)count; ++i)
                CONSTRUCTOR_APPEND_ELT(
                    elts,
                    size_int(i),
                    build_int_cstu(TREE_TYPE(type),
                                   i < (unsigned)TREE_STRING_LENGTH(init)
                                       ? (unsigned char)TREE_STRING_POINTER(init)[i]
                                       : 0));
            init = build_constructor(type, elts);
        }
        for (uint64_t i = 0; i < count; ++i)
            product_leaves(original,
                           TREE_TYPE(type),
                           constructor_element(init, NULL_TREE, i, true),
                           path + "[" + std::to_string(i) + "]",
                           list,
                           vars);
    } else if (TREE_CODE(type) == RECORD_TYPE) {
        uint64_t field_idx = 0;
        for (tree f = TYPE_FIELDS(type); f; f = DECL_CHAIN(f))
            if (TREE_CODE(f) == FIELD_DECL) {
                if (!DECL_NAME(f)) {
                    error_at(at(original),
                             "|c>: anonymous quantum fields need explicit access paths");
                    continue;
                }
                tree f_init = constructor_element(init, f, field_idx++, false);
                if (TREE_CODE(TREE_TYPE(f)) == POINTER_TYPE) {
                    QuantumReference ref;
                    if (!f_init || !resolve_quantum_reference(f_init, ref) ||
                        TYPE_MAIN_VARIANT(TREE_TYPE(TREE_TYPE(f))) !=
                            TYPE_MAIN_VARIANT(ref.element_type)) {
                        error_at(
                            at(original),
                            "|c>: quantum struct pointer field needs an initialized checked borrow");
                        continue;
                    }
                    if (!ref.address)
                        ref.address = f_init;
                    ref.element_type = TREE_TYPE(TREE_TYPE(f));
                    tree pdecl = build_decl(
                        at(original),
                        VAR_DECL,
                        get_identifier((name_of(original) + path + "." + name_of(f)).c_str()),
                        TREE_TYPE(f));
                    DECL_CONTEXT(pdecl) = active_function;
                    quantum_references[pdecl] = ref;
                    quantum_products[original][path + "." + name_of(f)] = pdecl;
                    continue;
                }
                tree ftype = TREE_TYPE(f);
                if (DECL_BIT_FIELD(f) && f_init) {
                    unsigned bw = TYPE_PRECISION(ftype);
                    tree carrier = product_leaf_carrier_type(ftype);
                    if (bw < 64)
                        f_init = fold_build2_loc(at(original),
                                                 BIT_AND_EXPR,
                                                 carrier,
                                                 fold_convert(carrier, f_init),
                                                 build_int_cstu(carrier, (uint64_t{1} << bw) - 1));
                    else
                        f_init = fold_convert(carrier, f_init);
                    ftype = carrier;
                } else if (DECL_BIT_FIELD(f)) {
                    ftype = product_leaf_carrier_type(ftype);
                }
                product_leaves(original, ftype, f_init, path + "." + name_of(f), list, vars);
            }
    } else if (TREE_CODE(type) == UNION_TYPE) {
        uint64_t bytes = 0;
        if (!union_byte_size(type, bytes)) {
            error_at(at(original), "|c>: unsupported quantum union size");
            return;
        }
        std::vector<tree> byte_inits(bytes, build_zero_cst(unsigned_char_type_node));
        if (init && TREE_CODE(init) == CONSTRUCTOR && !vec_safe_is_empty(CONSTRUCTOR_ELTS(init))) {
            tree elt_idx = CONSTRUCTOR_ELT(init, 0)->index;
            tree elt_val = strip(CONSTRUCTOR_ELT(init, 0)->value);
            if (!elt_idx) {
                for (tree f = TYPE_FIELDS(type); f; f = DECL_CHAIN(f))
                    if (TREE_CODE(f) == FIELD_DECL) {
                        elt_idx = f;
                        break;
                    }
            }
            tree ftype =
                elt_idx && TREE_CODE(elt_idx) == FIELD_DECL ? TREE_TYPE(elt_idx) : NULL_TREE;
            if (ftype && elt_val) {
                if (TREE_CODE(ftype) == ARRAY_TYPE) {
                    for (uint64_t i = 0; i < bytes; ++i) {
                        tree elem = constructor_element(elt_val, NULL_TREE, i, true);
                        if (elem)
                            byte_inits[i] = fold_convert(unsigned_char_type_node, elem);
                    }
                } else {
                    tree wide = fold_convert(long_long_unsigned_type_node, elt_val);
                    for (uint64_t i = 0; i < bytes; ++i) {
                        unsigned shift = 8 * (unsigned)(BYTES_BIG_ENDIAN ? (bytes - 1 - i) : i);
                        tree shifted =
                            shift ? fold_build2_loc(at(original),
                                                    RSHIFT_EXPR,
                                                    long_long_unsigned_type_node,
                                                    wide,
                                                    build_int_cst(integer_type_node, shift))
                                  : wide;
                        byte_inits[i] = fold_convert(unsigned_char_type_node, shifted);
                    }
                }
            }
        }
        for (uint64_t i = 0; i < bytes; ++i)
            product_leaves(original,
                           unsigned_char_type_node,
                           byte_inits[i],
                           path + ".__byte" + std::to_string(i),
                           list,
                           vars);
    } else {
        type = product_leaf_carrier_type(type);
        int quals = TYPE_QUALS(type) | TYPE_QUAL_VOLATILE;
        if (TYPE_READONLY(TREE_TYPE(original)))
            quals |= TYPE_QUAL_CONST;
        tree decl = build_decl(at(original),
                               VAR_DECL,
                               get_identifier((name_of(original) + path).c_str()),
                               build_qualified_type(type, quals));
        DECL_CONTEXT(decl) = active_function;
        DECL_ATTRIBUTES(decl) = tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
        TREE_THIS_VOLATILE(decl) = TREE_SIDE_EFFECTS(decl) = 1;
        if (quals & TYPE_QUAL_CONST)
            TREE_READONLY(decl) = 1;
        DECL_INITIAL(decl) = init ? init : build_zero_cst(TREE_TYPE(decl));
        DECL_CHAIN(decl) = *vars;
        *vars = decl;
        quantum_products[original][path] = decl;
        append(list, build1(DECL_EXPR, void_type_node, decl));
    }
}

bool product_path_impl(tree node, tree &root, std::string &path, bool silent) {
    if (!node)
        return false;
    if (TREE_CODE(node) == VAR_DECL) {
        if (!quantum_products.count(node))
            return false;
        root = node;
        return true;
    }
    if (TREE_CODE(node) == INDIRECT_REF) {
        QuantumReference ref;
        if (!resolve_quantum_reference(TREE_OPERAND(node, 0), ref) || !ref.product_root)
            return false;
        root = ref.product_root;
        if (ref.product_count == 0) {
            if (ref.offset != 0) {
                if (!silent)
                    error_at(at(node),
                             "|c>: quantum pointer dereference is outside borrowed storage");
                return false;
            }
            path = ref.product_prefix;
            return true;
        }
        if (ref.offset < 0 || (uint64_t)ref.offset >= ref.product_count) {
            if (!silent)
                error_at(at(node), "|c>: quantum pointer dereference is outside borrowed storage");
            return false;
        }
        path = ref.product_prefix + "[" + std::to_string(ref.offset) + "]";
        return true;
    }
    if (TREE_CODE(node) == COMPONENT_REF) {
        if (!product_path_impl(TREE_OPERAND(node, 0), root, path, silent))
            return false;
        path += "." + name_of(TREE_OPERAND(node, 1));
        return true;
    }
    if (TREE_CODE(node) == ARRAY_REF) {
        if (!product_path_impl(TREE_OPERAND(node, 0), root, path, silent))
            return false;
        tree index = constant_array_index(TREE_OPERAND(node, 1));
        if (TREE_CODE(index) != INTEGER_CST || !tree_fits_uhwi_p(index)) {
            if (!silent)
                error_at(
                    at(node),
                    "|c>: quantum array access currently requires a constant index or a statically bounded for loop");
            return false;
        }
        path += "[" + std::to_string(tree_to_uhwi(index)) + "]";
        return true;
    }
    return false;
}

bool product_path(tree node, tree &root, std::string &path) {
    return product_path_impl(node, root, path, false);
}

bool collect_product_leaves(tree root,
                            tree type,
                            const std::string &prefix,
                            std::vector<tree> &out) {
    if (supported_quantum_scalar(type)) {
        auto leaf = quantum_products[root].find(prefix);
        if (leaf == quantum_products[root].end())
            return false;
        out.push_back(leaf->second);
        return true;
    }
    if (TREE_CODE(type) == ARRAY_TYPE) {
        uint64_t count = 0;
        if (!array_element_count(type, count))
            return false;
        for (uint64_t i = 0; i < count; ++i)
            if (!collect_product_leaves(
                    root, TREE_TYPE(type), prefix + "[" + std::to_string(i) + "]", out))
                return false;
        return true;
    }
    if (TREE_CODE(type) == RECORD_TYPE) {
        size_t before = out.size();
        bool saw_ptr = false;
        for (tree field = TYPE_FIELDS(type); field; field = DECL_CHAIN(field))
            if (TREE_CODE(field) == FIELD_DECL) {
                if (TREE_CODE(TREE_TYPE(field)) == POINTER_TYPE) {
                    saw_ptr = true;
                    continue;
                }
                tree ftype = DECL_BIT_FIELD(field) ? product_leaf_carrier_type(TREE_TYPE(field))
                                                   : TREE_TYPE(field);
                if (!collect_product_leaves(root, ftype, prefix + "." + name_of(field), out))
                    return false;
            }
        return out.size() > before || saw_ptr;
    }
    if (TREE_CODE(type) == UNION_TYPE) {
        uint64_t bytes = 0;
        if (!union_byte_size(type, bytes))
            return false;
        const auto &leaves = quantum_products[root];
        for (uint64_t i = 0; i < bytes; ++i) {
            auto leaf = leaves.find(prefix + ".__byte" + std::to_string(i));
            if (leaf == leaves.end())
                return false;
            out.push_back(leaf->second);
        }
        return bytes > 0;
    }
    return false;
}

bool resolve_quantum_reference(tree value, QuantumReference &reference) {
    value = strip(value);
    while (value && TREE_CODE(value) == SAVE_EXPR)
        value = strip(TREE_OPERAND(value, 0));
    if (!value)
        return false;
    auto existing = quantum_references.find(value);
    if (existing != quantum_references.end()) {
        reference = existing->second;
        return true;
    }
    if (TREE_CODE(value) == COMPONENT_REF) {
        tree root = NULL_TREE;
        std::string path;
        if (product_path_impl(value, root, path, true)) {
            auto leaf = quantum_products[root].find(path);
            if (leaf != quantum_products[root].end() && quantum_references.count(leaf->second)) {
                reference = quantum_references.at(leaf->second);
                return true;
            }
        }
    }
    auto alias = quantum_pointer_aliases.find(value);
    if (alias != quantum_pointer_aliases.end()) {
        if (!resolve_quantum_reference(alias->second, reference))
            return false;
        if (TYPE_READONLY(TREE_TYPE(TREE_TYPE(value))))
            reference.element_type = build_qualified_type(
                reference.element_type, TYPE_QUALS(reference.element_type) | TYPE_QUAL_CONST);
        return true;
    }
    if (TREE_CODE(value) == POINTER_PLUS_EXPR) {
        if (!resolve_quantum_reference(TREE_OPERAND(value, 0), reference))
            return false;
        tree bytes = strip(fold(TREE_OPERAND(value, 1))),
             size = TYPE_SIZE_UNIT(reference.element_type);
        if (!size || !tree_fits_uhwi_p(size) || !tree_to_uhwi(size) ||
            TREE_CODE(bytes) != INTEGER_CST)
            return false;
        int64_t delta = static_cast<int64_t>(TREE_INT_CST_LOW(bytes));
        uint64_t stride = tree_to_uhwi(size);
        if (delta % (int64_t)stride)
            return false;
        int64_t steps = delta / (int64_t)stride;
        if (steps > 4096 || steps < -4096)
            return false;
        reference.offset += steps;
        if (reference.address)
            reference.address = value;
        return reference.offset >= 0 && reference.offset <= (int64_t)reference.count();
    }
    if (TREE_CODE(value) != ADDR_EXPR)
        return false;
    tree storage = strip(TREE_OPERAND(value, 0));
    tree root = NULL_TREE;
    std::string prefix;
    if (TREE_CODE(TREE_TYPE(storage)) == ARRAY_TYPE &&
        product_path_impl(storage, root, prefix, true)) {
        tree elem_type = TREE_TYPE(TREE_TYPE(storage));
        uint64_t size = 0;
        if ((supported_quantum_scalar(elem_type) || TREE_CODE(elem_type) == RECORD_TYPE ||
             TREE_CODE(elem_type) == ARRAY_TYPE || TREE_CODE(elem_type) == UNION_TYPE) &&
            array_element_count(TREE_TYPE(storage), size)) {
            for (uint64_t i = 0; i < size; ++i)
                if (!collect_product_leaves(root,
                                            elem_type,
                                            prefix + "[" + std::to_string(i) + "]",
                                            reference.elements))
                    return false;
            reference.element_type = elem_type;
            reference.offset = 0;
            reference.leaves_per_element = reference.elements.size() / size;
            if (TREE_CODE(elem_type) == RECORD_TYPE || TREE_CODE(elem_type) == ARRAY_TYPE ||
                TREE_CODE(elem_type) == UNION_TYPE) {
                reference.product_root = root;
                reference.product_prefix = prefix;
                reference.product_count = size;
            }
            return true;
        }
    }
    if (TREE_CODE(storage) == ARRAY_REF) {
        tree array = strip(TREE_OPERAND(storage, 0)),
             index = constant_array_index(TREE_OPERAND(storage, 1));
        uint64_t size = 0;
        if (TREE_CODE(TREE_TYPE(array)) == ARRAY_TYPE &&
            array_element_count(TREE_TYPE(array), size) && TREE_CODE(index) == INTEGER_CST &&
            tree_fits_uhwi_p(index) && product_path_impl(array, root, prefix, true)) {
            tree elem_type = TREE_TYPE(TREE_TYPE(array));
            if (supported_quantum_scalar(elem_type) || TREE_CODE(elem_type) == RECORD_TYPE ||
                TREE_CODE(elem_type) == ARRAY_TYPE || TREE_CODE(elem_type) == UNION_TYPE) {
                uint64_t offset = tree_to_uhwi(index);
                if (offset > size)
                    return false;
                for (uint64_t i = 0; i < size; ++i)
                    if (!collect_product_leaves(root,
                                                elem_type,
                                                prefix + "[" + std::to_string(i) + "]",
                                                reference.elements))
                        return false;
                reference.element_type = elem_type;
                reference.offset = (int64_t)offset;
                reference.leaves_per_element = reference.elements.size() / size;
                if (TREE_CODE(elem_type) == RECORD_TYPE || TREE_CODE(elem_type) == ARRAY_TYPE ||
                    TREE_CODE(elem_type) == UNION_TYPE) {
                    reference.product_root = root;
                    reference.product_prefix = prefix;
                    reference.product_count = size;
                }
                return true;
            }
        }
    }
    if ((TREE_CODE(TREE_TYPE(storage)) == RECORD_TYPE ||
         TREE_CODE(TREE_TYPE(storage)) == UNION_TYPE) &&
        product_path_impl(storage, root, prefix, true)) {
        if (!collect_product_leaves(root, TREE_TYPE(storage), prefix, reference.elements))
            return false;
        reference.element_type = TREE_TYPE(storage);
        reference.offset = 0;
        reference.leaves_per_element = reference.elements.size();
        reference.product_root = root;
        reference.product_prefix = prefix;
        reference.product_count = 0;
        return true;
    }
    if (TREE_CODE(storage) == INDIRECT_REF)
        return resolve_quantum_reference(TREE_OPERAND(storage, 0), reference);
    storage = expand_quantum_program(storage);
    if (!quantum(storage))
        return false;
    reference.elements = {storage};
    reference.offset = 0;
    reference.leaves_per_element = 1;
    reference.element_type = TREE_TYPE(storage);
    return true;
}

tree reference_element(tree value) {
    if (TREE_CODE(value) != INDIRECT_REF || TREE_CODE(TREE_TYPE(value)) == RECORD_TYPE)
        return NULL_TREE;
    QuantumReference reference;
    if (!resolve_quantum_reference(TREE_OPERAND(value, 0), reference))
        return NULL_TREE;
    if (TYPE_MAIN_VARIANT(TREE_TYPE(value)) != TYPE_MAIN_VARIANT(reference.element_type)) {
        error_at(
            at(value),
            "|c>: reinterpreting quantum storage through a different pointer element type needs a byte-access contract");
        return build_zero_cst(TREE_TYPE(value));
    }
    if (reference.offset >= (int64_t)reference.elements.size()) {
        error_at(at(value), "|c>: quantum pointer dereference is outside borrowed storage");
        return build_zero_cst(TREE_TYPE(value));
    }
    tree element = reference.elements[(size_t)reference.offset];
    if (TYPE_READONLY(TREE_TYPE(value)))
        return fold_convert(TREE_TYPE(value), element);
    return element;
}

// C library calls are recognized by declaration identity, rather than spelling
// alone. A user definition with the same name retains its ordinary C behavior.
bool standard_memory_copy(tree fn, bool &move) {
    if (!fn || (DECL_SAVED_TREE(fn) && !in_system_header_at(DECL_SOURCE_LOCATION(fn))))
        return false;
    bool copy = fndecl_built_in_p(fn, BUILT_IN_MEMCPY);
    move = fndecl_built_in_p(fn, BUILT_IN_MEMMOVE);
    if (!copy && !move && DECL_EXTERNAL(fn) && TREE_PUBLIC(fn) &&
        in_system_header_at(DECL_SOURCE_LOCATION(fn))) {
        copy = name_of(fn) == "memcpy" || name_of(fn) == "__cket_memcpy";
        move = name_of(fn) == "memmove" || name_of(fn) == "__cket_memmove";
    }
    return copy || move;
}

bool standard_integer_division(tree fn) {
    if (!fn || !DECL_EXTERNAL(fn) || !TREE_PUBLIC(fn) ||
        !in_system_header_at(DECL_SOURCE_LOCATION(fn)))
        return false;
    std::string name = name_of(fn);
    return name == "div" || name == "ldiv" || name == "lldiv" || name == "imaxdiv";
}

std::string standard_ctype(tree call) {
    if (!call || TREE_CODE(call) != CALL_EXPR)
        return "";
    tree fn = get_callee_fndecl(call);
    if (fn && fn == decimal_space_fn)
        return "isspace";
    if (!fn || !TREE_PUBLIC(fn) || !in_system_header_at(DECL_SOURCE_LOCATION(fn)))
        return "";
    std::string name = name_of(fn), effect = intrinsic(call);
    if (effect.compare(0, 6, "ctype:") == 0)
        name = effect.substr(6);
    const char *names[] = {"isalnum",
                           "isalpha",
                           "isblank",
                           "iscntrl",
                           "isdigit",
                           "isgraph",
                           "islower",
                           "isprint",
                           "ispunct",
                           "isspace",
                           "isupper",
                           "isxdigit",
                           "tolower",
                           "toupper"};
    for (const char *candidate : names)
        if (name == candidate)
            return name;
    return "";
}

tree snapshot_classical_leaves(tree value, std::map<tree, tree> &captures) {
    if (!value || CONSTANT_CLASS_P(value) || TYPE_P(value))
        return value;
    auto code = TREE_CODE(value);
    if (!has_quantum(value) && supported_quantum_scalar(TREE_TYPE(value)) &&
        (code == VAR_DECL || code == ARRAY_REF || code == COMPONENT_REF || code == INDIRECT_REF)) {
        auto found = captures.find(value);
        if (found == captures.end()) {
            tree saved = save_expr(value);
            cpu_library_saves.insert(saved);
            found = captures.emplace(value, saved).first;
        }
        return found->second;
    }
    if (DECL_P(value) || !EXPR_P(value))
        return value;
    tree result = copy_node(value);
    for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
        TREE_OPERAND(result, i) = snapshot_classical_leaves(TREE_OPERAND(value, i), captures);
    return result;
}

tree expand_integer_division(tree call) {
    if (call_expr_nargs(call) != 2 ||
        (!has_quantum(CALL_EXPR_ARG(call, 0)) && !has_quantum(CALL_EXPR_ARG(call, 1))))
        return NULL_TREE;
    std::map<tree, tree> captures;
    tree arguments[2];
    for (unsigned i = 0; i < 2; ++i) {
        tree argument = CALL_EXPR_ARG(call, i);
        if (has_quantum(argument) && !quantum_pure_expression(argument)) {
            error_at(
                at(call),
                "|c>: quantum integer-division arguments currently require pure quantum expressions; effectful quantum arguments need sequenced capture");
            return call;
        }
        if (has_quantum(argument))
            arguments[i] = snapshot_classical_leaves(argument, captures);
        else {
            arguments[i] = save_expr(argument);
            cpu_library_saves.insert(arguments[i]);
        }
    }
    tree type = TREE_TYPE(call);
    if (TREE_CODE(type) != RECORD_TYPE) {
        error_at(at(call), "|c>: integer-division library result requires a checked product type");
        return call;
    }
    vec<constructor_elt, va_gc> *elements = NULL;
    unsigned fields = 0;
    for (tree field = TYPE_FIELDS(type); field; field = DECL_CHAIN(field)) {
        if (TREE_CODE(field) != FIELD_DECL)
            continue;
        std::string name = name_of(field);
        tree field_type = TREE_TYPE(field);
        if ((name != "quot" && name != "rem") || !INTEGRAL_TYPE_P(field_type) ||
            TYPE_PRECISION(field_type) > 64 || TYPE_UNSIGNED(field_type) || DECL_BIT_FIELD(field)) {
            error_at(at(call), "|c>: integer-division library product layout is unsupported");
            return call;
        }
        tree numerator = fold_convert(field_type, arguments[0]),
             denominator = fold_convert(field_type, arguments[1]);
        // Do not fold remainder by minus one to zero: the complete C call is
        // undefined when its quotient is not representable, even if unused.
        tree value = build2_loc(at(call),
                                name == "quot" ? TRUNC_DIV_EXPR : TRUNC_MOD_EXPR,
                                field_type,
                                numerator,
                                denominator);
        CONSTRUCTOR_APPEND_ELT(elements, field, value);
        ++fields;
    }
    if (fields != 2) {
        error_at(at(call), "|c>: integer-division library product must contain quot and rem");
        return call;
    }
    tree result = build_constructor(type, elements);
    quantum_division_products.insert(result);
    return result;
}

tree expand_byte_copy(tree call, bool move);
tree expand_dynamic_memory(tree call, bool move, bool set);

tree expand_memory_copy(tree call, bool move) {
    if (call_expr_nargs(call) != 3)
        return NULL_TREE;
    QuantumReference destination, source;
    bool quantum_destination = resolve_quantum_reference(CALL_EXPR_ARG(call, 0), destination);
    bool quantum_source = resolve_quantum_reference(CALL_EXPR_ARG(call, 1), source);
    if (!quantum_destination && !quantum_source)
        return expand_byte_copy(call, move);
    auto reject = [call](const char *message) -> tree {
        error_at(at(call), "%s", message);
        return build_zero_cst(TREE_TYPE(call));
    };
    if (!quantum_destination || !quantum_source)
        return expand_byte_copy(call, move);
    tree bytes = strip(fold(CALL_EXPR_ARG(call, 2)));
    if (!bytes || TREE_CODE(bytes) != INTEGER_CST || !tree_fits_uhwi_p(bytes))
        return expand_dynamic_memory(call, move, false);
    tree target_size = TYPE_SIZE_UNIT(destination.element_type),
         source_size = TYPE_SIZE_UNIT(source.element_type);
    if (!target_size || !source_size || !tree_fits_uhwi_p(target_size) ||
        !tree_fits_uhwi_p(source_size) || !tree_to_uhwi(target_size) ||
        tree_to_uhwi(target_size) != tree_to_uhwi(source_size))
        return expand_byte_copy(call, move);
    bool aggregate_copy =
        TYPE_MAIN_VARIANT(destination.element_type) == TYPE_MAIN_VARIANT(source.element_type) &&
        (TREE_CODE(destination.element_type) == RECORD_TYPE ||
         TREE_CODE(destination.element_type) == UNION_TYPE) &&
        destination.leaves_per_element == source.leaves_per_element &&
        destination.leaves_per_element > 0;
    if (!aggregate_copy &&
        (!INTEGRAL_TYPE_P(destination.element_type) || !INTEGRAL_TYPE_P(source.element_type) ||
         TYPE_PRECISION(destination.element_type) != tree_to_uhwi(target_size) * BITS_PER_UNIT ||
         TYPE_PRECISION(source.element_type) != tree_to_uhwi(source_size) * BITS_PER_UNIT))
        return expand_byte_copy(call, move);
    uint64_t extent = tree_to_uhwi(bytes), stride = tree_to_uhwi(target_size);
    if (extent % stride)
        return expand_byte_copy(call, move);
    uint64_t elem_count = extent / stride;
    uint64_t lpe = aggregate_copy ? destination.leaves_per_element : 1;
    uint64_t leaf_count = elem_count * lpe;
    if (destination.offset < 0 || source.offset < 0 ||
        (uint64_t)destination.offset > destination.count() ||
        (uint64_t)source.offset > source.count() ||
        elem_count > destination.count() - (uint64_t)destination.offset ||
        elem_count > source.count() - (uint64_t)source.offset)
        return reject("|c>: quantum memory copy exceeds its checked storage bounds");
    if (leaf_count > 4096)
        return reject("|c>: quantum memory copy exceeds the 4096-element synthesis bound");
    if (TYPE_READONLY(destination.element_type))
        return reject("|c>: quantum memory copy requires mutable destination storage");
    std::vector<std::pair<tree, tree>> pairs;
    std::map<tree, unsigned> source_positions;
    size_t dst_base = (size_t)destination.offset * lpe;
    size_t src_base = (size_t)source.offset * lpe;
    for (unsigned i = 0; i < leaf_count; ++i) {
        tree target = destination.elements[dst_base + i], input = source.elements[src_base + i];
        if (aggregate_copy &&
            TYPE_MAIN_VARIANT(TREE_TYPE(target)) != TYPE_MAIN_VARIANT(TREE_TYPE(input)))
            return reject("|c>: quantum aggregate copy leaves must have compatible types");
        if (readonly_quantum_borrows.count(target))
            return reject("|c>: quantum memory copy cannot write through a read-only borrow");
        pairs.emplace_back(target, input);
        source_positions.emplace(input, i);
    }
    uint64_t count = leaf_count;
    // If a write aliases another source, read that source first. For contiguous
    // ranges this reproduces memmove's forward/backward ordering without a
    // classical temporary or an ancilla holding an uncleared copy.
    std::vector<unsigned> indegree(count, 0), next(count, (unsigned)count), ready;
    for (unsigned i = 0; i < count; ++i) {
        auto overlap = source_positions.find(pairs[i].first);
        if (overlap == source_positions.end())
            continue;
        if (!move)
            return reject("|c>: overlapping quantum memcpy has undefined C behavior; use memmove");
        unsigned reader = overlap->second;
        if (reader != i) {
            next[reader] = i;
            ++indegree[i];
        }
    }
    for (unsigned i = 0; i < count; ++i)
        if (!indegree[i])
            ready.push_back(i);
    QuantumMemoryCopy operation;
    for (size_t i = 0; i < ready.size(); ++i) {
        unsigned index = ready[i];
        operation.elements.push_back(pairs[index]);
        if (next[index] != count && !--indegree[next[index]])
            ready.push_back(next[index]);
    }
    if (operation.elements.size() != count)
        return reject("|c>: cyclic quantum memory aliases need retained snapshot storage");
    tree marker =
        build_fn_decl("__cket_memory_copy", build_function_type(TREE_TYPE(call), NULL_TREE));
    std::vector<tree> arguments;
    for (const auto &pair : operation.elements) {
        arguments.push_back(pair.first);
        arguments.push_back(pair.second);
    }
    tree result =
        build_call_expr_loc_array(at(call), marker, (int)arguments.size(), arguments.data());
    quantum_memory_copies.emplace(result, std::move(operation));
    return result;
}

tree expand_extra_stdlib_call(tree call);
tree expand_extra_stdlib_relation(tree expr);

#include "quantum_value_program.inc"
#include "quantum_memory.inc"
#include "quantum_byte_copy.inc"
#include "quantum_heap_transfer.inc"
#include "quantum_dynamic_memory.inc"
#include "quantum_decimal.inc"
#include "quantum_search_writes.inc"

#include "quantum_memory_returns.inc"

// A standard memory function returns its destination, independently of the
// quantum data. Emit its writes once, then retain only a checked address alias.
bool static_constant_byte(tree elem, uint8_t &out) {
    if (!elem || TREE_CODE(elem) != VAR_DECL || !DECL_INITIAL(elem))
        return false;
    tree v = strip(DECL_INITIAL(elem));
    if (TREE_CODE(v) != INTEGER_CST || !tree_fits_shwi_p(v))
        return false;
    out = (uint8_t)tree_to_shwi(v);
    return true;
}

static bool
static_byte_cannot_be_delim_or_nul(tree expr, const std::string &delim, unsigned depth = 0) {
    if (!expr || depth > 16)
        return false;
    expr = strip(expr);
    if (TREE_CODE(expr) == INTEGER_CST && (tree_fits_uhwi_p(expr) || tree_fits_shwi_p(expr))) {
        unsigned char ch = static_cast<unsigned char>(TREE_INT_CST_LOW(expr));
        return ch != 0 && delim.find((char)ch) == std::string::npos;
    }
    if (TREE_CODE(expr) == COND_EXPR)
        return static_byte_cannot_be_delim_or_nul(TREE_OPERAND(expr, 1), delim, depth + 1) &&
               static_byte_cannot_be_delim_or_nul(TREE_OPERAND(expr, 2), delim, depth + 1);
    if (TREE_CODE(expr) == VAR_DECL && !quantum_mutated_storage.count(expr) && DECL_INITIAL(expr))
        return static_byte_cannot_be_delim_or_nul(DECL_INITIAL(expr), delim, depth + 1);
    return false;
}

bool expand_pointer_borrow(tree decl, tree &prefix) {
    tree type = TREE_TYPE(decl), initial = strip(DECL_INITIAL(decl));
    if (TREE_CODE(type) != POINTER_TYPE || !initial)
        return false;
    if (TREE_CODE(initial) == CALL_EXPR) {
        tree fn = get_callee_fndecl(initial);
        std::string fname = fn ? name_of(fn) : "";
        bool ext_sys = fn && DECL_EXTERNAL(fn) && TREE_PUBLIC(fn) &&
                       in_system_header_at(DECL_SOURCE_LOCATION(fn));
        if (ext_sys && (fname == "bsearch" || fname == "__cket_bsearch") &&
            call_expr_nargs(initial) == 5) {
            QuantumReference key_ref, base_ref;
            if (!resolve_quantum_reference(CALL_EXPR_ARG(initial, 0), key_ref) ||
                !resolve_quantum_reference(CALL_EXPR_ARG(initial, 1), base_ref))
                return false;
            tree count_cst = strip(fold(CALL_EXPR_ARG(initial, 2)));
            tree size_cst = strip(fold(CALL_EXPR_ARG(initial, 3)));
            if (!count_cst || TREE_CODE(count_cst) != INTEGER_CST || !tree_fits_uhwi_p(count_cst) ||
                !size_cst || TREE_CODE(size_cst) != INTEGER_CST || !tree_fits_uhwi_p(size_cst)) {
                error_at(at(decl), "|c>: quantum bsearch requires constant count and element size");
                prefix = build_empty_stmt(at(decl));
                return true;
            }
            uint64_t n = tree_to_uhwi(count_cst), sz = tree_to_uhwi(size_cst);
            tree esz = TYPE_SIZE_UNIT(base_ref.element_type);
            if (!esz || !tree_fits_uhwi_p(esz) || sz != tree_to_uhwi(esz) ||
                base_ref.leaves_per_element != 1 || key_ref.offset < 0 ||
                (size_t)key_ref.offset >= key_ref.elements.size() || base_ref.offset < 0 ||
                (uint64_t)base_ref.offset + n > base_ref.elements.size() || n == 0 || n > 16) {
                error_at(at(decl), "|c>: quantum bsearch bounds or element layout unsupported");
                prefix = build_empty_stmt(at(decl));
                return true;
            }
            tree pointed = TREE_TYPE(type);
            if (!VOID_TYPE_P(pointed) &&
                TYPE_MAIN_VARIANT(pointed) != TYPE_MAIN_VARIANT(base_ref.element_type)) {
                error_at(at(decl), "|c>: bsearch return pointer requires compatible element type");
                prefix = build_empty_stmt(at(decl));
                return true;
            }
            tree etype = TYPE_MAIN_VARIANT(base_ref.element_type);
            tree cmp_arg = strip(CALL_EXPR_ARG(initial, 4));
            if (TREE_CODE(cmp_arg) == ADDR_EXPR)
                cmp_arg = strip(TREE_OPERAND(cmp_arg, 0));
            if (classify_scalar_comparator(cmp_arg, etype) == QsortComparatorKind::Unsupported) {
                error_at(
                    at(decl),
                    "|c>: quantum bsearch requires a direct ascending or descending comparator matching element type");
                prefix = build_empty_stmt(at(decl));
                return true;
            }
            tree key_elem = key_ref.elements[(size_t)key_ref.offset];
            unsigned elem_bits = TYPE_PRECISION(etype);
            auto mask_val = [elem_bits](uint64_t v) -> uint64_t {
                return elem_bits >= 64 ? v : (v & ((uint64_t{1} << elem_bits) - 1));
            };
            std::set<uint64_t> key_vals;
            bool key_known = extract_static_value_set(key_elem, key_vals);
            std::vector<tree> slice_keys(base_ref.elements.begin() + (size_t)base_ref.offset,
                                         base_ref.elements.begin() + (size_t)base_ref.offset + n);
            bool always_found = false;
            bool always_missing = key_known && !key_vals.empty();
            if (key_known && key_vals.size() == 1) {
                uint64_t kv = mask_val(*key_vals.begin());
                auto def_it = quantum_definite_multiset_members.find(slice_keys);
                if (def_it != quantum_definite_multiset_members.end()) {
                    for (uint64_t dv : def_it->second)
                        if (mask_val(dv) == kv)
                            always_found = true;
                }
            }
            for (uint64_t i = 0; i < n; ++i) {
                std::set<uint64_t> elem_vals;
                if (!extract_static_value_set(slice_keys[i], elem_vals) || elem_vals.empty()) {
                    always_missing = false;
                    continue;
                }
                if (key_known && key_vals.size() == 1 && elem_vals.size() == 1 &&
                    mask_val(*elem_vals.begin()) == mask_val(*key_vals.begin()))
                    always_found = true;
                if (always_missing) {
                    for (uint64_t kv : key_vals)
                        for (uint64_t ev : elem_vals)
                            if (mask_val(kv) == mask_val(ev))
                                always_missing = false;
                }
            }
            if (always_missing) {
                DECL_INITIAL(decl) = build_zero_cst(type);
                prefix = build1_loc(at(decl), DECL_EXPR, void_type_node, decl);
                return true;
            }
            tree expr = build_zero_cst(etype);
            tree found_expr = boolean_false_node;
            for (uint64_t i = n; i > 0; --i) {
                tree arr_elem = base_ref.elements[(size_t)base_ref.offset + (i - 1)];
                tree eq = fold_build2_loc(at(decl),
                                          EQ_EXPR,
                                          boolean_type_node,
                                          fold_convert(etype, arr_elem),
                                          fold_convert(etype, key_elem));
                expr = fold_build3_loc(
                    at(decl), COND_EXPR, etype, eq, fold_convert(etype, arr_elem), expr);
                found_expr =
                    fold_build2_loc(at(decl), TRUTH_ORIF_EXPR, boolean_type_node, eq, found_expr);
            }
            std::string hname = "__cket_bsearch_hit_" + std::to_string(auto_clean_zeros.size());
            tree hit_val = build_decl(at(decl),
                                      VAR_DECL,
                                      get_identifier(hname.c_str()),
                                      build_qualified_type(etype, TYPE_QUAL_VOLATILE));
            DECL_CONTEXT(hit_val) = active_function;
            DECL_ATTRIBUTES(hit_val) =
                tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
            DECL_ARTIFICIAL(hit_val) = TREE_THIS_VOLATILE(hit_val) = TREE_SIDE_EFFECTS(hit_val) = 1;
            DECL_INITIAL(hit_val) = fold_convert(TREE_TYPE(hit_val), expr);
            auto_clean_zeros.insert(hit_val);
            DECL_CHAIN(hit_val) = cpu_patch_locals;
            cpu_patch_locals = hit_val;
            tree seq = alloc_stmt_list();
            append(
                &seq,
                expand_quantum_program(build1_loc(at(decl), DECL_EXPR, void_type_node, hit_val)));
            if (!always_found) {
                std::string fname_b =
                    "__cket_bsearch_found_" + std::to_string(auto_clean_zeros.size());
                tree found_var =
                    build_decl(at(decl),
                               VAR_DECL,
                               get_identifier(fname_b.c_str()),
                               build_qualified_type(boolean_type_node, TYPE_QUAL_VOLATILE));
                DECL_CONTEXT(found_var) = active_function;
                DECL_ATTRIBUTES(found_var) =
                    tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
                DECL_ARTIFICIAL(found_var) = TREE_THIS_VOLATILE(found_var) =
                    TREE_SIDE_EFFECTS(found_var) = 1;
                DECL_INITIAL(found_var) = fold_convert(TREE_TYPE(found_var), found_expr);
                auto_clean_zeros.insert(found_var);
                DECL_CHAIN(found_var) = cpu_patch_locals;
                cpu_patch_locals = found_var;
                append(&seq,
                       expand_quantum_program(
                           build1_loc(at(decl), DECL_EXPR, void_type_node, found_var)));
                quantum_bsearch_found[decl] = found_var;
            }
            prefix = seq;
            QuantumReference hit_ref;
            hit_ref.elements = {hit_val};
            hit_ref.offset = 0;
            hit_ref.leaves_per_element = 1;
            hit_ref.element_type = pointed;
            hit_ref.address = CALL_EXPR_ARG(initial, 1);
            quantum_references[decl] = hit_ref;
            DECL_INITIAL(decl) = NULL_TREE;
            return true;
        }
        if (ext_sys && (fname == "strtok" || fname == "__cket_strtok") &&
            call_expr_nargs(initial) == 2) {
            std::string delim;
            if (!extract_string_literal(CALL_EXPR_ARG(initial, 1), delim)) {
                error_at(at(decl), "|c>: quantum strtok requires a literal delimiter string");
                prefix = build_empty_stmt(at(decl));
                return true;
            }
            tree arg0 = CALL_EXPR_ARG(initial, 0);
            bool reset_scan = !integer_zerop(strip(arg0));
            tree source_addr = reset_scan ? arg0 : strtok_last_address;
            QuantumReference ref;
            if (!source_addr || !resolve_quantum_reference(source_addr, ref)) {
                if (!reset_scan) {
                    error_at(at(decl),
                             "|c>: quantum strtok continuation requires a prior quantum string");
                    prefix = build_empty_stmt(at(decl));
                    return true;
                }
                return false;
            }
            if (!reset_scan)
                ref.offset = (int64_t)strtok_next_offset;
            size_t start = ref.offset >= 0 ? (size_t)ref.offset : 0;
            if (start > ref.elements.size())
                start = ref.elements.size();
            prefix = build_empty_stmt(at(decl));
            size_t token_start = start;
            bool exhausted = true;
            for (size_t k = start; k < ref.elements.size(); ++k) {
                uint8_t ch = 0;
                if (static_constant_byte(ref.elements[k], ch) &&
                    !quantum_mutated_storage.count(ref.elements[k])) {
                    if (ch == 0) {
                        token_start = k;
                        break;
                    }
                    if (delim.find((char)ch) != std::string::npos) {
                        token_start = k + 1;
                        continue;
                    }
                    token_start = k;
                    exhausted = false;
                    break;
                }
                if (static_byte_cannot_be_delim_or_nul(ref.elements[k], delim)) {
                    token_start = k;
                    exhausted = false;
                    break;
                }
                error_at(
                    at(decl),
                    "|c>: quantum strtok cannot scan across a byte whose delimiter or NUL status is superposed");
                return true;
            }
            strtok_last_address = source_addr;
            if (exhausted) {
                strtok_next_offset = token_start;
                DECL_INITIAL(decl) = build_zero_cst(type);
                prefix = build1_loc(at(decl), DECL_EXPR, void_type_node, decl);
                return true;
            }
            ref.offset = (int64_t)token_start;
            size_t found_delim = ref.elements.size();
            for (size_t k = token_start; k < ref.elements.size(); ++k) {
                uint8_t ch = 0;
                if (static_constant_byte(ref.elements[k], ch) &&
                    !quantum_mutated_storage.count(ref.elements[k])) {
                    if (ch == 0)
                        break;
                    if (delim.find((char)ch) != std::string::npos) {
                        found_delim = k;
                        break;
                    }
                    continue;
                }
                if (static_byte_cannot_be_delim_or_nul(ref.elements[k], delim))
                    continue;
                error_at(
                    at(decl),
                    "|c>: quantum strtok cannot scan across a byte whose delimiter or NUL status is superposed");
                return true;
            }
            if (found_delim < ref.elements.size()) {
                quantum_mutated_storage.insert(ref.elements[found_delim]);
                quantum_value_sets.erase(ref.elements[found_delim]);
                tree zero_stmt = expand_quantum_program(
                    build2_loc(at(decl),
                               MODIFY_EXPR,
                               TREE_TYPE(ref.elements[found_delim]),
                               ref.elements[found_delim],
                               build_zero_cst(TREE_TYPE(ref.elements[found_delim]))));
                prefix = zero_stmt;
                strtok_next_offset = found_delim + 1;
            } else {
                strtok_next_offset = ref.elements.size();
            }
            if (!ref.address)
                ref.address = source_addr;
            quantum_references[decl] = ref;
            DECL_INITIAL(decl) = NULL_TREE;
            return true;
        }
    }
    tree address = initial;
    bool memory_call = false, move = false;
    if (TREE_CODE(initial) == CALL_EXPR && call_expr_nargs(initial) >= 2) {
        tree fn = get_callee_fndecl(initial);
        memory_call =
            standard_memory_set(fn) || standard_memory_copy(fn, move) || standard_string_copy(fn);
        if (memory_call)
            address = CALL_EXPR_ARG(initial, 0);
    }
    QuantumByteRange range;
    if (!resolve_byte_range(address, range) || !range.quantum)
        return false;
    QuantumReference reference;
    bool has_reference = resolve_quantum_reference(address, reference);
    tree pointed = TREE_TYPE(type), actual = range.element_type;
    bool character = TYPE_MAIN_VARIANT(pointed) == char_type_node ||
                     TYPE_MAIN_VARIANT(pointed) == signed_char_type_node ||
                     TYPE_MAIN_VARIANT(pointed) == unsigned_char_type_node;
    bool compatible =
        TREE_CODE(pointed) == VOID_TYPE || character ||
        TYPE_MAIN_VARIANT(pointed) == TYPE_MAIN_VARIANT(actual) ||
        (has_reference && TYPE_MAIN_VARIANT(pointed) == TYPE_MAIN_VARIANT(reference.element_type));
    if (!compatible || (TYPE_READONLY(actual) && !TYPE_READONLY(pointed))) {
        error_at(
            at(decl),
            "|c>: memory return pointer requires a compatible checked borrow without discarding const");
        prefix = build_empty_stmt(at(decl));
        return true;
    }
    prefix = memory_call ? expand_quantum_program(initial) : build_empty_stmt(at(decl));
    if (memory_call && !quantum_memory_copies.count(prefix) && !quantum_memory_sets.count(prefix) &&
        !quantum_value_programs.count(prefix) && !quantum_native_memory.count(prefix)) {
        // The normal adapter already emitted its storage/count/CPU-boundary diagnostic.
        return true;
    }
    quantum_pointer_aliases[decl] = address;
    if (has_reference) {
        if (!reference.address)
            reference.address = address;
        if (TYPE_READONLY(pointed))
            reference.element_type = build_qualified_type(
                reference.element_type, TYPE_QUALS(reference.element_type) | TYPE_QUAL_CONST);
        quantum_references[decl] = reference;
    }
    DECL_INITIAL(decl) = NULL_TREE;
    return true;
}

// GCC POINTER_DIFF_EXPR is a byte difference. The C frontend supplies
// the separate EXACT_DIV_EXPR for sizeof(*pointer); dividing here as well
// would silently return the wrong element distance for 16/32/64-bit types.
tree expand_pointer_difference(tree value) {
    tree left = strip(TREE_OPERAND(value, 0)), right = strip(TREE_OPERAND(value, 1));
    if (!left || !right || TREE_CODE(TREE_TYPE(left)) != POINTER_TYPE ||
        TREE_CODE(TREE_TYPE(right)) != POINTER_TYPE)
        return NULL_TREE;
    QuantumByteRange a, b;
    bool qa = resolve_byte_range(left, a) && a.quantum;
    bool qb = resolve_byte_range(right, b) && b.quantum;
    if (!qa && !qb && !has_quantum(left) && !has_quantum(right))
        return NULL_TREE;
    auto reject = [value](const char *message) -> tree {
        error_at(at(value), "%s", message);
        return build_zero_cst(TREE_TYPE(value));
    };
    if (!qa || !qb)
        return reject("|c>: quantum pointer subtraction requires two statically checked borrows");
    if (a.elements != b.elements || a.stride != b.stride)
        return reject("|c>: quantum pointer subtraction requires the same checked storage object");
    uint64_t magnitude = a.offset >= b.offset ? a.offset - b.offset : b.offset - a.offset;
    tree type = TREE_TYPE(value);
    if (!INTEGRAL_TYPE_P(type) || TYPE_UNSIGNED(type))
        return reject(
            "|c>: quantum pointer subtraction needs a supported signed pointer-difference type");
    unsigned precision = TYPE_PRECISION(type);
    if (!precision || precision > 64)
        return reject(
            "|c>: quantum pointer subtraction needs a supported signed pointer-difference type");
    uint64_t maximum = precision == 64 ? (uint64_t)INT64_MAX : (uint64_t{1} << (precision - 1)) - 1;
    // Checked storage is small, but retain an explicit representability guard
    // before converting the unsigned address distance into a signed constant.
    if (magnitude > maximum)
        return reject(
            "|c>: quantum pointer subtraction exceeds its signed difference representation");
    int64_t bytes = static_cast<int64_t>(magnitude);
    if (a.offset < b.offset)
        bytes = -bytes;
    // This observes addresses only. No quantum register is read or measured.
    return build_int_cst(type, bytes);
}

tree expand_pointer_relation(tree value) {
    tree left = strip(TREE_OPERAND(value, 0)), right = strip(TREE_OPERAND(value, 1));
    if (!left || !right || TREE_CODE(TREE_TYPE(left)) != POINTER_TYPE ||
        TREE_CODE(TREE_TYPE(right)) != POINTER_TYPE)
        return NULL_TREE;
    QuantumByteRange a, b;
    bool qa = resolve_byte_range(left, a) && a.quantum;
    bool qb = resolve_byte_range(right, b) && b.quantum;
    auto code = TREE_CODE(value);
    bool equal = code == EQ_EXPR || code == NE_EXPR;
    if (equal && ((qa && integer_zerop(right)) || (qb && integer_zerop(left))))
        return build_int_cst(TREE_TYPE(value), code == NE_EXPR);
    if (!qa || !qb)
        return NULL_TREE;
    bool result;
    if (a.elements == b.elements && a.stride == b.stride) {
        switch (code) {
        case EQ_EXPR:
            result = a.offset == b.offset;
            break;
        case NE_EXPR:
            result = a.offset != b.offset;
            break;
        case LT_EXPR:
            result = a.offset < b.offset;
            break;
        case LE_EXPR:
            result = a.offset <= b.offset;
            break;
        case GT_EXPR:
            result = a.offset > b.offset;
            break;
        case GE_EXPR:
            result = a.offset >= b.offset;
            break;
        default:
            return NULL_TREE;
        }
    } else {
        // Cross-object order and potentially adjacent one-past addresses need
        // more layout information. Do not invent a host address for either.
        if (!equal || a.offset >= a.size() || b.offset >= b.size())
            return NULL_TREE;
        result = a.elements[(size_t)(a.offset / a.stride)] ==
                     b.elements[(size_t)(b.offset / b.stride)] &&
                 a.offset % a.stride == b.offset % b.stride;
        if (code == NE_EXPR)
            result = !result;
    }
    return build_int_cst(TREE_TYPE(value), result);
}

#include "quantum_coherent_index.inc"

tree indexed_access(tree original, const std::vector<tree> &elements, tree index, bool readonly) {
    index = expand_quantum_program(index);
    if (has_quantum(index)) {
        return coherent_indexed_access(original, elements, index, readonly);
    }
    tree marker = build_fn_decl(
        "__cket_indexed_storage",
        build_function_type_list(TREE_TYPE(original), long_long_unsigned_type_node, NULL_TREE));
    tree saved = save_expr(fold_convert(long_long_unsigned_type_node, index));
    tree result = build_call_expr_loc(at(original), marker, 1, saved);
    quantum_indexed_accesses.emplace(result, QuantumIndexedAccess{elements, saved, readonly});
    quantum_indexed_read_indices.emplace(result, saved);
    return result;
}

bool readonly_quantum_borrow_access(tree value) {
    if (!value)
        return false;
    QuantumHeapAccess heap;
    if (heap_access(value, heap))
        return heap.readonly;
    tree storage = strip(value);
    if (readonly_quantum_borrows.count(storage))
        return true;
    if (quantum_indexed_accesses.count(storage))
        return quantum_indexed_accesses.at(storage).readonly;
    if (quantum_coherent_accesses.count(storage))
        return quantum_coherent_accesses.at(storage).readonly;
    tree base = storage;
    while (base && (TREE_CODE(base) == COMPONENT_REF ||
                    (TREE_CODE(base) == ARRAY_REF &&
                     TREE_CODE(TREE_TYPE(TREE_OPERAND(base, 0))) == ARRAY_TYPE)))
        base = strip(TREE_OPERAND(base, 0));
    if (base && (TREE_CODE(base) == INDIRECT_REF || TREE_CODE(base) == ARRAY_REF)) {
        QuantumReference reference;
        tree pointer = TREE_OPERAND(base, 0);
        if (resolve_quantum_reference(pointer, reference)) {
            if (TYPE_READONLY(reference.element_type))
                return true;
            size_t first = (size_t)reference.offset * reference.leaves_per_element;
            size_t end =
                TREE_CODE(base) == INDIRECT_REF
                    ? std::min(first + reference.leaves_per_element, reference.elements.size())
                    : reference.elements.size();
            for (size_t i = first; i < end; ++i)
                if (readonly_quantum_borrows.count(reference.elements[i]))
                    return true;
        }
    }
    return false;
}

bool readonly_quantum_access(tree value) {
    if (!value)
        return false;
    if (readonly_quantum_borrow_access(value))
        return true;
    tree storage = strip(value);
    if (quantum(storage) && (TYPE_READONLY(TREE_TYPE(value)) || TYPE_READONLY(TREE_TYPE(storage))))
        return true;
    tree root = NULL_TREE;
    std::string prefix;
    if (product_path_impl(storage, root, prefix, true) && root &&
        (TYPE_READONLY(TREE_TYPE(value)) || TYPE_READONLY(TREE_TYPE(root))))
        return true;
    return false;
}

tree dynamic_product_access(tree value) {
    auto existing = indexed_expansions.find(value);
    if (existing != indexed_expansions.end())
        return existing->second;
    if ((TREE_CODE(value) == ARRAY_REF || TREE_CODE(value) == COMPONENT_REF) &&
        supported_quantum_scalar(TREE_TYPE(value))) {
        std::string suffix;
        tree cursor = value;
        bool suffix_ok = true;
        while (cursor && (TREE_CODE(cursor) == COMPONENT_REF || TREE_CODE(cursor) == ARRAY_REF)) {
            if (TREE_CODE(cursor) == COMPONENT_REF) {
                suffix = "." + name_of(TREE_OPERAND(cursor, 1)) + suffix;
                cursor = strip(TREE_OPERAND(cursor, 0));
                continue;
            }
            tree idx = constant_array_index(TREE_OPERAND(cursor, 1));
            if (TREE_CODE(idx) != INTEGER_CST)
                break;
            tree arr_type = TREE_TYPE(TREE_OPERAND(cursor, 0));
            uint64_t arr_dim = 0;
            if (TREE_CODE(arr_type) != ARRAY_TYPE || !array_element_count(arr_type, arr_dim) ||
                !tree_fits_shwi_p(idx) || tree_to_shwi(idx) < 0 ||
                (uint64_t)tree_to_shwi(idx) >= arr_dim) {
                suffix_ok = false;
                break;
            }
            suffix = "[" + std::to_string(tree_to_uhwi(idx)) + "]" + suffix;
            cursor = strip(TREE_OPERAND(cursor, 0));
        }
        if (suffix_ok && cursor && TREE_CODE(cursor) == ARRAY_REF) {
            tree base = strip(TREE_OPERAND(cursor, 0)), type = TREE_TYPE(base);
            tree index = constant_array_index(TREE_OPERAND(cursor, 1));
            tree root = NULL_TREE;
            std::string prefix;
            uint64_t count = 0;
            if (TREE_CODE(type) == ARRAY_TYPE && array_element_count(type, count) &&
                TREE_CODE(index) != INTEGER_CST && product_path_impl(base, root, prefix, true)) {
                std::vector<tree> elements;
                const auto &leaves = quantum_products.at(root);
                for (uint64_t i = 0; i < count; ++i) {
                    auto found = leaves.find(prefix + "[" + std::to_string(i) + "]" + suffix);
                    if (found == leaves.end()) {
                        elements.clear();
                        break;
                    }
                    elements.push_back(found->second);
                }
                if (!elements.empty()) {
                    bool ro = TYPE_READONLY(TREE_TYPE(value)) || readonly_quantum_access(base);
                    tree selected = indexed_access(
                        value, elements, strip_sanitizer_wrapper(TREE_OPERAND(cursor, 1)), ro);
                    indexed_expansions[value] = selected;
                    return selected;
                }
            }
        }

        struct AccessStep {
            bool dynamic;
            std::string suffix;
            tree index;
            uint64_t dim;
        };

        std::vector<AccessStep> steps;
        tree node = value;
        bool chain_ok = true, any_quantum_index = false;
        unsigned dynamic_dims = 0;
        while (node && (TREE_CODE(node) == COMPONENT_REF || TREE_CODE(node) == ARRAY_REF)) {
            if (TREE_CODE(node) == COMPONENT_REF) {
                steps.push_back({false, "." + name_of(TREE_OPERAND(node, 1)), NULL_TREE, 0});
                node = strip(TREE_OPERAND(node, 0));
                continue;
            }
            tree arr_type = TREE_TYPE(TREE_OPERAND(node, 0));
            uint64_t dim = 0;
            if (TREE_CODE(arr_type) != ARRAY_TYPE || !array_element_count(arr_type, dim)) {
                chain_ok = false;
                break;
            }
            tree raw_idx = strip_sanitizer_wrapper(TREE_OPERAND(node, 1));
            tree idx = constant_array_index(raw_idx);
            if (TREE_CODE(idx) == INTEGER_CST) {
                if (!tree_fits_shwi_p(idx) || tree_to_shwi(idx) < 0 ||
                    (uint64_t)tree_to_shwi(idx) >= dim) {
                    chain_ok = false;
                    break;
                }
                steps.push_back(
                    {false, "[" + std::to_string(tree_to_uhwi(idx)) + "]", NULL_TREE, 0});
            } else {
                steps.push_back({true, "", raw_idx, dim});
                any_quantum_index |= has_quantum(raw_idx);
                ++dynamic_dims;
            }
            node = strip(TREE_OPERAND(node, 0));
        }
        tree root = NULL_TREE;
        std::string root_prefix;
        if (chain_ok && dynamic_dims >= 2 && any_quantum_index &&
            product_path_impl(node, root, root_prefix, true)) {
            std::vector<std::string> paths = {root_prefix};
            tree all_valid = boolean_true_node;
            tree flat_index = build_zero_cst(unsigned_type_node);
            for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
                if (!it->dynamic) {
                    for (std::string &p : paths)
                        p += it->suffix;
                    continue;
                }
                if (!it->dim || paths.size() > 64 / it->dim) {
                    paths.clear();
                    break;
                }
                tree idx_expr = expand_quantum_program(it->index);
                tree idx_type = TYPE_MAIN_VARIANT(TREE_TYPE(idx_expr));
                if (!INTEGRAL_TYPE_P(idx_type) || TYPE_PRECISION(idx_type) > 64 ||
                    !quantum_pure_expression(idx_expr)) {
                    paths.clear();
                    break;
                }
                if (!has_quantum(idx_expr)) {
                    idx_expr = save_expr(idx_expr);
                    cpu_library_saves.insert(idx_expr);
                }
                tree promoted = TYPE_PRECISION(idx_type) < TYPE_PRECISION(integer_type_node)
                                    ? integer_type_node
                                    : idx_type;
                tree conv_idx = fold_convert(promoted, idx_expr);
                tree step_valid = build2_loc(at(value),
                                             LT_EXPR,
                                             boolean_type_node,
                                             conv_idx,
                                             build_int_cstu(promoted, it->dim));
                if (!TYPE_UNSIGNED(idx_type))
                    step_valid = build2_loc(at(value),
                                            TRUTH_ANDIF_EXPR,
                                            boolean_type_node,
                                            build2_loc(at(value),
                                                       GE_EXPR,
                                                       boolean_type_node,
                                                       conv_idx,
                                                       build_zero_cst(promoted)),
                                            step_valid);
                all_valid = build2_loc(
                    at(value), TRUTH_ANDIF_EXPR, boolean_type_node, all_valid, step_valid);
                flat_index = build2_loc(at(value),
                                        PLUS_EXPR,
                                        unsigned_type_node,
                                        build2_loc(at(value),
                                                   MULT_EXPR,
                                                   unsigned_type_node,
                                                   flat_index,
                                                   build_int_cstu(unsigned_type_node, it->dim)),
                                        fold_convert(unsigned_type_node, idx_expr));
                std::vector<std::string> next_paths;
                next_paths.reserve(paths.size() * it->dim);
                for (const std::string &p : paths)
                    for (uint64_t i = 0; i < it->dim; ++i)
                        next_paths.push_back(p + "[" + std::to_string(i) + "]");
                paths = std::move(next_paths);
            }
            if (!paths.empty()) {
                std::vector<tree> elements;
                const auto &leaves = quantum_products.at(root);
                for (const std::string &p : paths) {
                    auto found = leaves.find(p);
                    if (found == leaves.end()) {
                        elements.clear();
                        break;
                    }
                    elements.push_back(found->second);
                }
                if (!elements.empty()) {
                    bool ro = TYPE_READONLY(TREE_TYPE(value)) || readonly_quantum_access(node);
                    tree combined_index =
                        build3_loc(at(value),
                                   COND_EXPR,
                                   unsigned_type_node,
                                   all_valid,
                                   flat_index,
                                   build_int_cstu(unsigned_type_node, elements.size()));
                    tree selected = indexed_access(value, elements, combined_index, ro);
                    indexed_expansions[value] = selected;
                    return selected;
                }
            }
        }
        if (suffix_ok && !suffix.empty() && cursor && TREE_CODE(cursor) == INDIRECT_REF) {
            tree pointer = strip(TREE_OPERAND(cursor, 0));
            if (TREE_CODE(pointer) == POINTER_PLUS_EXPR) {
                QuantumReference reference;
                if (resolve_quantum_reference(TREE_OPERAND(pointer, 0), reference) &&
                    reference.product_root) {
                    tree bytes = TREE_OPERAND(pointer, 1),
                         size = TYPE_SIZE_UNIT(reference.element_type);
                    if (TREE_CODE(strip(fold(bytes))) != INTEGER_CST && size &&
                        tree_fits_uhwi_p(size)) {
                        std::vector<tree> field_elements;
                        const auto &leaves = quantum_products.at(reference.product_root);
                        uint64_t count = reference.product_count ? reference.product_count : 1;
                        for (uint64_t i = 0; i < count; ++i) {
                            std::string key = reference.product_count
                                                  ? reference.product_prefix + "[" +
                                                        std::to_string(i) + "]" + suffix
                                                  : reference.product_prefix + suffix;
                            auto found = leaves.find(key);
                            if (found == leaves.end()) {
                                field_elements.clear();
                                break;
                            }
                            field_elements.push_back(found->second);
                        }
                        if (!field_elements.empty()) {
                            if (has_quantum(bytes)) {
                                tree index =
                                    unscaled_quantum_pointer_index(bytes, tree_to_uhwi(size));
                                if (!index || reference.offset < 0 ||
                                    reference.offset >= (int64_t)field_elements.size()) {
                                    error_at(
                                        at(value),
                                        "|c>: coherent pointer indexing requires a checked nonempty borrow and the original nonnegative element index before pointer-byte scaling");
                                    return build_zero_cst(TREE_TYPE(value));
                                }
                                std::vector<tree> slice(field_elements.begin() + reference.offset,
                                                        field_elements.end());
                                tree selected =
                                    indexed_access(value,
                                                   slice,
                                                   index,
                                                   TYPE_READONLY(reference.element_type) ||
                                                       TYPE_READONLY(TREE_TYPE(value)));
                                indexed_expansions[value] = selected;
                                return selected;
                            }
                            tree index = fold_build2(
                                TRUNC_DIV_EXPR,
                                long_long_integer_type_node,
                                fold_convert(long_long_integer_type_node, bytes),
                                build_int_cst(long_long_integer_type_node, tree_to_uhwi(size)));
                            index = fold_build2(
                                PLUS_EXPR,
                                long_long_integer_type_node,
                                index,
                                build_int_cst(long_long_integer_type_node, reference.offset));
                            tree selected = indexed_access(value,
                                                           field_elements,
                                                           index,
                                                           TYPE_READONLY(reference.element_type) ||
                                                               TYPE_READONLY(TREE_TYPE(value)));
                            tree unscaled =
                                unscaled_quantum_pointer_index(bytes, tree_to_uhwi(size));
                            tree read_index = NULL_TREE;
                            if (unscaled && reference.offset >= 0 &&
                                reference.offset < (int64_t)field_elements.size()) {
                                tree raw =
                                    save_expr(fold_convert(long_long_unsigned_type_node, unscaled));
                                tree valid = fold_build2_loc(
                                    at(value),
                                    LT_EXPR,
                                    boolean_type_node,
                                    raw,
                                    build_int_cstu(long_long_unsigned_type_node,
                                                   field_elements.size() - reference.offset));
                                tree absolute = fold_build2_loc(
                                    at(value),
                                    PLUS_EXPR,
                                    long_long_unsigned_type_node,
                                    raw,
                                    build_int_cstu(long_long_unsigned_type_node, reference.offset));
                                read_index = save_expr(
                                    fold_build3_loc(at(value),
                                                    COND_EXPR,
                                                    long_long_unsigned_type_node,
                                                    valid,
                                                    absolute,
                                                    build_int_cstu(long_long_unsigned_type_node,
                                                                   field_elements.size())));
                            }
                            quantum_indexed_read_indices[selected] = read_index;
                            indexed_expansions[value] = selected;
                            return selected;
                        }
                    }
                }
            }
        }
    }
    if (TREE_CODE(value) == INDIRECT_REF) {
        tree pointer = strip(TREE_OPERAND(value, 0));
        if (TREE_CODE(pointer) != POINTER_PLUS_EXPR)
            return NULL_TREE;
        QuantumReference reference;
        if (!resolve_quantum_reference(TREE_OPERAND(pointer, 0), reference))
            return NULL_TREE;
        if (TYPE_MAIN_VARIANT(TREE_TYPE(value)) != TYPE_MAIN_VARIANT(reference.element_type)) {
            error_at(
                at(value),
                "|c>: indexed quantum pointer access must preserve the borrowed C element type");
            return build_zero_cst(TREE_TYPE(value));
        }
        tree bytes = TREE_OPERAND(pointer, 1), size = TYPE_SIZE_UNIT(reference.element_type);
        if (TREE_CODE(strip(fold(bytes))) == INTEGER_CST || !size || !tree_fits_uhwi_p(size))
            return NULL_TREE;
        if (has_quantum(bytes)) {
            tree index = unscaled_quantum_pointer_index(bytes, tree_to_uhwi(size));
            if (!index || reference.offset < 0 ||
                reference.offset >= (int64_t)reference.elements.size()) {
                error_at(
                    at(value),
                    "|c>: coherent pointer indexing requires a checked nonempty borrow and the original nonnegative element index before pointer-byte scaling");
                return build_zero_cst(TREE_TYPE(value));
            }
            std::vector<tree> elements(reference.elements.begin() + reference.offset,
                                       reference.elements.end());
            tree selected =
                indexed_access(value, elements, index, TYPE_READONLY(reference.element_type));
            indexed_expansions[value] = selected;
            return selected;
        }
        tree index = fold_build2(TRUNC_DIV_EXPR,
                                 long_long_integer_type_node,
                                 fold_convert(long_long_integer_type_node, bytes),
                                 build_int_cst(long_long_integer_type_node, tree_to_uhwi(size)));
        index = fold_build2(PLUS_EXPR,
                            long_long_integer_type_node,
                            index,
                            build_int_cst(long_long_integer_type_node, reference.offset));
        tree selected =
            indexed_access(value, reference.elements, index, TYPE_READONLY(reference.element_type));
        // A value read must check the element index before byte scaling could
        // wrap. Preserve the older lvalue metadata for its existing operations.
        tree unscaled = unscaled_quantum_pointer_index(bytes, tree_to_uhwi(size));
        tree read_index = NULL_TREE;
        if (unscaled && reference.offset >= 0 &&
            reference.offset < (int64_t)reference.elements.size()) {
            tree raw = save_expr(fold_convert(long_long_unsigned_type_node, unscaled));
            tree valid =
                fold_build2_loc(at(value),
                                LT_EXPR,
                                boolean_type_node,
                                raw,
                                build_int_cstu(long_long_unsigned_type_node,
                                               reference.elements.size() - reference.offset));
            tree absolute =
                fold_build2_loc(at(value),
                                PLUS_EXPR,
                                long_long_unsigned_type_node,
                                raw,
                                build_int_cstu(long_long_unsigned_type_node, reference.offset));
            read_index = save_expr(fold_build3_loc(
                at(value),
                COND_EXPR,
                long_long_unsigned_type_node,
                valid,
                absolute,
                build_int_cstu(long_long_unsigned_type_node, reference.elements.size())));
        }
        quantum_indexed_read_indices[selected] = read_index;
        indexed_expansions[value] = selected;
        return selected;
    }
    return NULL_TREE;
}

tree expand_static_loop_pair(tree decl_stmt, tree loop) {
    if (!loop || (TREE_CODE(loop) != FOR_STMT && TREE_CODE(loop) != WHILE_STMT &&
                  TREE_CODE(loop) != DO_STMT))
        return NULL_TREE;
    auto unwrap_stmt_expr = [](tree node) {
        while (node) {
            if (TREE_CODE(node) == STATEMENT_LIST) {
                auto it = tsi_start(node);
                if (tsi_end_p(it) || !tsi_one_before_end_p(it))
                    break;
                node = tsi_stmt(it);
            } else if (CONVERT_EXPR_P(node) || TREE_CODE(node) == NON_LVALUE_EXPR ||
                       TREE_CODE(node) == CLEANUP_POINT_EXPR ||
                       (TREE_CODE_CLASS(TREE_CODE(node)) == tcc_statement &&
                        TREE_CODE_LENGTH(TREE_CODE(node)) == 1)) {
                node = TREE_OPERAND(node, 0);
            } else {
                break;
            }
        }
        return node;
    };
    bool is_while = TREE_CODE(loop) == WHILE_STMT;
    bool is_do = TREE_CODE(loop) == DO_STMT;
    tree counter = NULL_TREE, start_node = NULL_TREE;
    if (decl_stmt) {
        if (!is_while && !is_do && FOR_INIT_STMT(loop))
            return NULL_TREE;
        if (TREE_CODE(decl_stmt) == DECL_EXPR) {
            counter = DECL_EXPR_DECL(decl_stmt);
            if (counter && DECL_INITIAL(counter))
                start_node = strip(DECL_INITIAL(counter));
        } else {
            tree init_expr = unwrap_stmt_expr(decl_stmt);
            if (init_expr && TREE_CODE(init_expr) == MODIFY_EXPR) {
                counter = strip(TREE_OPERAND(init_expr, 0));
                start_node = strip(TREE_OPERAND(init_expr, 1));
            }
        }
    } else if (!is_while && !is_do && FOR_INIT_STMT(loop)) {
        tree init_expr = unwrap_stmt_expr(FOR_INIT_STMT(loop));
        if (init_expr && TREE_CODE(init_expr) == MODIFY_EXPR) {
            counter = strip(TREE_OPERAND(init_expr, 0));
            start_node = strip(TREE_OPERAND(init_expr, 1));
        }
    }
    if (!counter || TREE_CODE(counter) != VAR_DECL || quantum(counter) || !start_node ||
        TREE_CODE(start_node) != INTEGER_CST)
        return NULL_TREE;
    tree raw_cond = is_while ? WHILE_COND(loop)
                    : is_do  ? DO_COND(loop)
                             : FOR_COND(loop),
         cond = raw_cond, quantum_guard = NULL_TREE,
         step = (is_while || is_do) ? NULL_TREE : FOR_EXPR(loop),
         raw_body = (is_while || is_do) ? NULL_TREE : FOR_BODY(loop);
    if (is_while || is_do) {
        tree body = is_while ? WHILE_BODY(loop) : DO_BODY(loop);
        if (!body)
            return NULL_TREE;
        if (TREE_CODE(body) == STATEMENT_LIST) {
            std::vector<tree> items;
            for (auto it = tsi_start(body); !tsi_end_p(it); tsi_next(&it))
                if (!empty_switch_stmt(tsi_stmt(it)))
                    items.push_back(tsi_stmt(it));
            if (items.empty())
                return NULL_TREE;
            step = items.back();
            items.pop_back();
            raw_body = alloc_stmt_list();
            for (tree item : items)
                append(&raw_body, item);
        } else if (TREE_CODE(body) == BIND_EXPR &&
                   TREE_CODE(BIND_EXPR_BODY(body)) == STATEMENT_LIST) {
            std::vector<tree> items;
            for (auto it = tsi_start(BIND_EXPR_BODY(body)); !tsi_end_p(it); tsi_next(&it))
                if (!empty_switch_stmt(tsi_stmt(it)))
                    items.push_back(tsi_stmt(it));
            if (items.empty())
                return NULL_TREE;
            step = items.back();
            items.pop_back();
            tree list = alloc_stmt_list();
            for (tree item : items)
                append(&list, item);
            raw_body = copy_node(body);
            BIND_EXPR_BODY(raw_body) = list;
        } else {
            return NULL_TREE;
        }
    }
    auto match_counter_comparison = [counter](tree node, tree_code &cmp_code, tree &bound) -> bool {
        if (!node || !COMPARISON_CLASS_P(node))
            return false;
        tree lhs = strip(TREE_OPERAND(node, 0)), rhs = strip(TREE_OPERAND(node, 1));
        if (lhs && TREE_CODE(lhs) == VAR_DECL && lhs != counter && known_cpu_constants.count(lhs))
            lhs = build_int_cstu(TREE_TYPE(lhs), known_cpu_constants.at(lhs));
        if (rhs && TREE_CODE(rhs) == VAR_DECL && rhs != counter && known_cpu_constants.count(rhs))
            rhs = build_int_cstu(TREE_TYPE(rhs), known_cpu_constants.at(rhs));
        if (lhs == counter && TREE_CODE(rhs) == INTEGER_CST) {
            cmp_code = TREE_CODE(node);
            bound = rhs;
            return true;
        }
        if (rhs == counter && TREE_CODE(lhs) == INTEGER_CST) {
            switch (TREE_CODE(node)) {
            case LT_EXPR:
                cmp_code = GT_EXPR;
                break;
            case LE_EXPR:
                cmp_code = GE_EXPR;
                break;
            case GT_EXPR:
                cmp_code = LT_EXPR;
                break;
            case GE_EXPR:
                cmp_code = LE_EXPR;
                break;
            case NE_EXPR:
                cmp_code = NE_EXPR;
                break;
            default:
                return false;
            }
            bound = lhs;
            return true;
        }
        return false;
    };
    tree_code cmp_code = ERROR_MARK;
    tree bound_node = NULL_TREE;
    if (cond && TREE_CODE(cond) == TRUTH_ANDIF_EXPR) {
        tree left = TREE_OPERAND(cond, 0), right = TREE_OPERAND(cond, 1);
        if (match_counter_comparison(left, cmp_code, bound_node)) {
            cond = left;
            quantum_guard = right;
        } else if (match_counter_comparison(right, cmp_code, bound_node)) {
            cond = right;
            quantum_guard = left;
        }
    } else {
        match_counter_comparison(cond, cmp_code, bound_node);
    }
    if (quantum_guard) {
        auto guard_quantum_storage = [](tree *node, int *walk, void *) -> tree {
            if (quantum(*node) || quantum_products.count(*node) || quantum_references.count(*node))
                return *node;
            if (DECL_P(*node) || TYPE_P(*node))
                *walk = 0;
            return NULL_TREE;
        };
        auto guard_impure = [](tree *node, int *walk, void *) -> tree {
            auto code = TREE_CODE(*node);
            if (code == CALL_EXPR || code == MODIFY_EXPR || code == INIT_EXPR ||
                code == COMPOUND_EXPR || code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR ||
                code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR || code == ADDR_EXPR)
                return *node;
            if (DECL_P(*node) || TYPE_P(*node))
                *walk = 0;
            return NULL_TREE;
        };
        if (!walk_tree(&quantum_guard, guard_quantum_storage, nullptr, nullptr) ||
            walk_tree(&quantum_guard, guard_impure, nullptr, nullptr))
            return NULL_TREE;
    }
    step = strip(unwrap_stmt_expr(step));
    if (!cond || !step || !bound_node)
        return NULL_TREE;
    auto operation = TREE_CODE(step);
    int64_t increment = 0;
    if ((operation == PREINCREMENT_EXPR || operation == POSTINCREMENT_EXPR) &&
        strip(TREE_OPERAND(step, 0)) == counter) {
        increment = 1;
    } else if ((operation == PREDECREMENT_EXPR || operation == POSTDECREMENT_EXPR) &&
               strip(TREE_OPERAND(step, 0)) == counter) {
        increment = -1;
    } else if (operation == MODIFY_EXPR && strip(TREE_OPERAND(step, 0)) == counter) {
        tree rhs = strip(TREE_OPERAND(step, 1));
        if (rhs && (TREE_CODE(rhs) == PLUS_EXPR || TREE_CODE(rhs) == MINUS_EXPR)) {
            tree op0 = strip(TREE_OPERAND(rhs, 0)), op1 = strip(TREE_OPERAND(rhs, 1));
            if (op0 == counter && TREE_CODE(op1) == INTEGER_CST && tree_fits_shwi_p(op1)) {
                int64_t delta = tree_to_shwi(op1);
                if (delta >= -1000000 && delta <= 1000000)
                    increment = TREE_CODE(rhs) == MINUS_EXPR ? -delta : delta;
            } else if (TREE_CODE(rhs) == PLUS_EXPR && op1 == counter &&
                       TREE_CODE(op0) == INTEGER_CST && tree_fits_shwi_p(op0)) {
                int64_t delta = tree_to_shwi(op0);
                if (delta >= -1000000 && delta <= 1000000)
                    increment = delta;
            }
        }
    }
    if (!increment)
        return NULL_TREE;
    // Unroll only when it enables currently unsupported product/control lives.
    bool useful = quantum_guard != NULL_TREE, safe = true;
    auto has_quantum_switch = [](tree root_stmt) {
        auto finder = [](tree *n, int *w, void *) -> tree {
            auto c = TREE_CODE(*n);
            if ((c == SWITCH_STMT && has_quantum(SWITCH_COND(*n))) ||
                quantum_switch_conds.count(*n))
                return *n;
            if (DECL_P(*n) || TYPE_P(*n) || c == FOR_STMT || c == WHILE_STMT || c == DO_STMT)
                *w = 0;
            return NULL_TREE;
        };
        tree p = root_stmt;
        return walk_tree(&p, finder, nullptr, nullptr) != NULL_TREE;
    };
    bool quantum_switch_loop = has_quantum_switch(raw_body);
    if (quantum_switch_loop) {
        std::map<tree, tree> sw_clone;
        raw_body = expand_structured_switches(clone_quantum_tree(raw_body, sw_clone));
        std::set<tree> bind_owned;
        auto collect_bind_vars = [](tree *n, int *, void *d) -> tree {
            if (TREE_CODE(*n) == BIND_EXPR)
                for (tree v = BIND_EXPR_VARS(*n); v; v = DECL_CHAIN(v))
                    static_cast<std::set<tree> *>(d)->insert(v);
            return NULL_TREE;
        };
        walk_tree(&raw_body, collect_bind_vars, &bind_owned, nullptr);
        tree cloned_vars = NULL_TREE;
        for (const auto &kv : sw_clone)
            if (TREE_CODE(kv.second) == VAR_DECL && !bind_owned.count(kv.second)) {
                DECL_CHAIN(kv.second) = cloned_vars;
                cloned_vars = kv.second;
            }
        if (cloned_vars)
            raw_body = build3(BIND_EXPR, void_type_node, cloned_vars, raw_body, NULL_TREE);
    }
    auto has_iter_continue = [](tree root_stmt) {
        auto finder = [](tree *n, int *w, void *) -> tree {
            auto c = TREE_CODE(*n);
            if (c == CONTINUE_STMT)
                return *n;
            if (DECL_P(*n) || TYPE_P(*n) || c == FOR_STMT || c == WHILE_STMT || c == DO_STMT)
                *w = 0;
            return NULL_TREE;
        };
        tree p = root_stmt;
        return walk_tree(&p, finder, nullptr, nullptr) != NULL_TREE;
    };
    auto elim_continues = [&has_iter_continue](auto &self, tree node, bool &stopped) -> tree {
        if (!node || DECL_P(node) || TYPE_P(node))
            return node;
        auto c = TREE_CODE(node);
        if (c == FOR_STMT || c == WHILE_STMT || c == DO_STMT)
            return node;
        if (c == CONTINUE_STMT) {
            stopped = true;
            return build_empty_stmt(at(node));
        }
        if (c == BIND_EXPR) {
            BIND_EXPR_BODY(node) = self(self, BIND_EXPR_BODY(node), stopped);
            return node;
        }
        if (c == COND_EXPR && TREE_TYPE(node) == void_type_node) {
            bool sy = false, sn = false;
            TREE_OPERAND(node, 1) = self(self, TREE_OPERAND(node, 1), sy);
            TREE_OPERAND(node, 2) = self(self, TREE_OPERAND(node, 2), sn);
            stopped = sy && sn;
            return node;
        }
        if (c == STATEMENT_LIST) {
            std::vector<tree> items;
            for (auto it = tsi_start(node); !tsi_end_p(it); tsi_next(&it))
                items.push_back(tsi_stmt(it));
            tree out = alloc_stmt_list();
            for (size_t i = 0; i < items.size(); ++i) {
                tree item = items[i];
                if (!has_iter_continue(item)) {
                    append(&out, item);
                    continue;
                }
                if (TREE_CODE(item) == COND_EXPR && TREE_TYPE(item) == void_type_node &&
                    i + 1 < items.size()) {
                    bool sy = false, sn = false;
                    tree y = self(self, TREE_OPERAND(item, 1), sy);
                    tree n = self(self, TREE_OPERAND(item, 2), sn);
                    tree rest = alloc_stmt_list();
                    for (size_t j = i + 1; j < items.size(); ++j)
                        append(&rest, items[j]);
                    if (!sy && !sn) {
                        tree ys = alloc_stmt_list();
                        append(&ys, y);
                        append(&ys, rest);
                        y = self(self, ys, sy);
                        std::map<tree, tree> empty_b;
                        tree ns = alloc_stmt_list();
                        append(&ns, n);
                        append(&ns, clone_quantum_tree(rest, empty_b));
                        n = self(self, ns, sn);
                    } else if (!sy) {
                        tree ys = alloc_stmt_list();
                        append(&ys, y);
                        append(&ys, rest);
                        y = self(self, ys, sy);
                    } else if (!sn) {
                        tree ns = alloc_stmt_list();
                        append(&ns, n);
                        append(&ns, rest);
                        n = self(self, ns, sn);
                    }
                    TREE_OPERAND(item, 1) = y;
                    TREE_OPERAND(item, 2) = n;
                    append(&out, item);
                    stopped = sy && sn;
                    break;
                }
                bool sub_stopped = false;
                append(&out, self(self, item, sub_stopped));
                if (sub_stopped) {
                    stopped = true;
                    break;
                }
            }
            return out;
        }
        return node;
    };
    if (quantum_switch_loop && has_iter_continue(raw_body)) {
        bool dummy = false;
        raw_body = elim_continues(elim_continues, raw_body, dummy);
    }
    tree content = raw_body;
    bool guard_uses_counter = quantum_guard && references_storage(quantum_guard, counter);
    if (guard_uses_counter) {
        std::set<tree> guard_vars;
        auto collect_guard_vars = [](tree *node, int *walk, void *data) -> tree {
            if (TREE_CODE(*node) == VAR_DECL || TREE_CODE(*node) == PARM_DECL)
                static_cast<std::set<tree> *>(data)->insert(*node);
            if (DECL_P(*node) || TYPE_P(*node))
                *walk = 0;
            return NULL_TREE;
        };
        walk_tree(&quantum_guard, collect_guard_vars, &guard_vars, nullptr);
        guard_vars.erase(counter);
        for (tree gv : guard_vars)
            if (walk_tree(&content, modified_value_parameter, gv, nullptr))
                return NULL_TREE;
    }

    struct Scan {
        tree counter;
        bool *useful, *safe;
    } scan{counter, &useful, &safe};

    auto inspect = [](tree *node, int *walk, void *data) -> tree {
        auto &s = *static_cast<Scan *>(data);
        tree value = *node;
        auto code = TREE_CODE(value);
        if (code == ARRAY_REF || code == INDIRECT_REF || code == VA_ARG_EXPR ||
            (code == DECL_EXPR &&
             lookup_attribute("cket_quant", DECL_ATTRIBUTES(DECL_EXPR_DECL(value)))) ||
            (code == COND_EXPR && has_quantum(TREE_OPERAND(value, 0))))
            *s.useful = true;
        if (code == CALL_EXPR) {
            bool move = false;
            tree fn = get_callee_fndecl(value);
            if (standard_memory_copy(fn, move) || standard_memory_compare(fn) ||
                standard_string_length(fn) || standard_string_span(fn) ||
                standard_string_copy(fn) || !standard_string_search(fn).empty() ||
                standard_memory_set(fn) || standard_decimal_conversion(fn) ||
                quantum_function(fn) || !standard_ctype(value).empty() ||
                !standard_float_math(fn, call_expr_nargs(value)).empty()) {
                auto quantum_storage = [](tree *node, int *walk, void *) -> tree {
                    if (quantum(*node) || quantum_products.count(*node) ||
                        quantum_references.count(*node))
                        return *node;
                    if (DECL_P(*node) || TYPE_P(*node))
                        *walk = 0;
                    return NULL_TREE;
                };
                tree call = value;
                if (walk_tree(&call, quantum_storage, nullptr, nullptr))
                    *s.useful = true;
            }
        }
        if (code == BREAK_STMT || code == CONTINUE_STMT || code == GOTO_EXPR || code == RETURN_EXPR)
            *s.safe = false;
        if ((code == MODIFY_EXPR || code == INIT_EXPR || code == PREINCREMENT_EXPR ||
             code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
             code == POSTDECREMENT_EXPR || code == ADDR_EXPR) &&
            strip(TREE_OPERAND(value, 0)) == s.counter)
            *s.safe = false;
        if (DECL_P(value) || TYPE_P(value))
            *walk = 0;
        return NULL_TREE;
    };
    walk_tree(&content, inspect, &scan, nullptr);
    if (!useful || !safe || !tree_fits_shwi_p(start_node) || !tree_fits_shwi_p(bound_node))
        return NULL_TREE;
    tree counter_type = TREE_TYPE(counter);
    if (!INTEGRAL_TYPE_P(counter_type) || TYPE_PRECISION(counter_type) > 64)
        return NULL_TREE;
    unsigned precision = TYPE_PRECISION(counter_type);
    int64_t minimum = TYPE_UNSIGNED(counter_type) ? 0
                      : precision == 64           ? INT64_MIN
                                                  : -(int64_t{1} << (precision - 1));
    int64_t maximum = precision == 64 || (TYPE_UNSIGNED(counter_type) && precision == 63)
                          ? INT64_MAX
                          : (int64_t{1} << (precision - (TYPE_UNSIGNED(counter_type) ? 0 : 1))) - 1;
    int64_t start = tree_to_shwi(start_node), stop = tree_to_shwi(bound_node);
    auto test = [cmp_code, stop](int64_t i) {
        switch (cmp_code) {
        case LT_EXPR:
            return i < stop;
        case LE_EXPR:
            return i <= stop;
        case GT_EXPR:
            return i > stop;
        case GE_EXPR:
            return i >= stop;
        case NE_EXPR:
            return i != stop;
        default:
            return false;
        }
    };
    if (cmp_code != LT_EXPR && cmp_code != LE_EXPR && cmp_code != GT_EXPR && cmp_code != GE_EXPR &&
        cmp_code != NE_EXPR)
        return NULL_TREE;
    std::vector<int64_t> indices;
    if (is_do) {
        for (int64_t i = start;;) {
            __int128 next = static_cast<__int128>(i) + increment;
            if (indices.size() == 4096 || i < minimum || i > maximum || next < minimum ||
                next > maximum) {
                error_at(at(loop),
                         "|c>: static quantum loop expansion exceeds its proven finite bound");
                return loop;
            }
            indices.push_back(i);
            i = static_cast<int64_t>(next);
            if (!test(i))
                break;
        }
    } else {
        for (int64_t i = start; test(i);
             i = static_cast<int64_t>(static_cast<__int128>(i) + increment)) {
            __int128 next = static_cast<__int128>(i) + increment;
            if (indices.size() == 4096 || i < minimum || i > maximum || next < minimum ||
                next > maximum) {
                error_at(at(loop),
                         "|c>: static quantum loop expansion exceeds its proven finite bound");
                return loop;
            }
            indices.push_back(i);
        }
    }
    tree result = alloc_stmt_list();
    tree cumulative_guard = NULL_TREE;
    for (size_t k = 0; k < indices.size(); ++k) {
        int64_t index = indices[k];
        std::map<tree, tree> bindings;
        bindings[counter] = build_int_cst(TREE_TYPE(counter), index);
        tree iter_body = clone_quantum_tree(raw_body, bindings);
        if (quantum_guard) {
            if (is_do && k == 0) {
                tree check_guard =
                    expand_quantum_program(clone_quantum_tree(quantum_guard, bindings));
                if (!has_quantum(check_guard) || !quantum_pure_expression(check_guard))
                    return NULL_TREE;
                append(&result, expand_quantum_program(iter_body));
                continue;
            }
            tree iter_guard =
                fold_convert(boolean_type_node, clone_quantum_tree(quantum_guard, bindings));
            if (guard_uses_counter && cumulative_guard)
                cumulative_guard = build2_loc(at(loop),
                                              TRUTH_ANDIF_EXPR,
                                              boolean_type_node,
                                              clone_quantum_tree(cumulative_guard, bindings),
                                              iter_guard);
            else
                cumulative_guard = iter_guard;
            tree expanded_guard =
                expand_quantum_program(clone_quantum_tree(cumulative_guard, bindings));
            if (!has_quantum(expanded_guard) || !quantum_pure_expression(expanded_guard))
                return NULL_TREE;
            iter_body = build3_loc(at(loop),
                                   COND_EXPR,
                                   void_type_node,
                                   expanded_guard,
                                   expand_quantum_program(iter_body),
                                   build_empty_stmt(at(loop)));
            append(&result, iter_body);
            continue;
        }
        append(&result, expand_quantum_program(iter_body));
    }
    return result;
}

tree expand_static_for_block(tree block) {
    tree counter = BIND_EXPR_VARS(block), body = BIND_EXPR_BODY(block);
    if (!counter || DECL_CHAIN(counter) || TREE_CODE(body) != STATEMENT_LIST)
        return NULL_TREE;
    std::vector<tree> stmts;
    for (auto it = tsi_start(body); !tsi_end_p(it); tsi_next(&it))
        stmts.push_back(tsi_stmt(it));
    if (stmts.size() != 2 || TREE_CODE(stmts[0]) != DECL_EXPR ||
        DECL_EXPR_DECL(stmts[0]) != counter)
        return NULL_TREE;
    return expand_static_loop_pair(stmts[0], stmts[1]);
}

tree expand_quantum_program(tree value) {
    if (!value)
        return value;
    if (quantum_heap_accesses.count(value) || quantum_heap_byte_reads.count(value) ||
        quantum_heap_updates.count(value) || quantum_native_memory.count(value))
        return value;
    auto code = TREE_CODE(value);
    if (code == MODIFY_EXPR || code == INIT_EXPR || code == PREINCREMENT_EXPR ||
        code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR) {
        tree target = strip(TREE_OPERAND(value, 0));
        if (TREE_CODE(target) == VAR_DECL) {
            known_cpu_constants.erase(target);
            if (code != INIT_EXPR) {
                quantum_mutated_storage.insert(target);
                quantum_value_sets.erase(target);
            }
        }
        if (code == MODIFY_EXPR && quantum_references.count(target)) {
            QuantumReference rhs_ref;
            tree rhs_val = strip(TREE_OPERAND(value, 1));
            if (rhs_val && resolve_quantum_reference(rhs_val, rhs_ref)) {
                auto &cur_ref = quantum_references.at(target);
                if (cur_ref.elements == rhs_ref.elements &&
                    TYPE_MAIN_VARIANT(cur_ref.element_type) ==
                        TYPE_MAIN_VARIANT(rhs_ref.element_type) &&
                    !has_quantum(rhs_val)) {
                    if (!cur_ref.dynamic_index) {
                        std::string iname = "__cket_ptr_idx_" + name_of(target);
                        tree idx_var = build_decl(
                            at(target), VAR_DECL, get_identifier(iname.c_str()), size_type_node);
                        DECL_CONTEXT(idx_var) = active_function;
                        DECL_ARTIFICIAL(idx_var) = 1;
                        DECL_INITIAL(idx_var) = build_int_cstu(size_type_node, cur_ref.offset);
                        DECL_CHAIN(idx_var) = cpu_patch_locals;
                        cpu_patch_locals = idx_var;
                        cur_ref.dynamic_index = idx_var;
                    }
                    return build2_loc(at(value),
                                      MODIFY_EXPR,
                                      size_type_node,
                                      cur_ref.dynamic_index,
                                      build_int_cstu(size_type_node, rhs_ref.offset));
                }
            }
        }
        auto match_pun_target = [](tree node, tree &bp_out, uint64_t &byte_idx_out) -> bool {
            node = strip(node);
            if (TREE_CODE(node) == ARRAY_REF) {
                tree base = strip(TREE_OPERAND(node, 0));
                tree idx = constant_array_index(TREE_OPERAND(node, 1));
                if (quantum_byte_pun_pointers.count(base) && idx && TREE_CODE(idx) == INTEGER_CST &&
                    tree_fits_uhwi_p(idx)) {
                    bp_out = base;
                    byte_idx_out = tree_to_uhwi(idx);
                    return true;
                }
            } else if (TREE_CODE(node) == INDIRECT_REF) {
                tree ptr = strip(TREE_OPERAND(node, 0));
                if (quantum_byte_pun_pointers.count(ptr)) {
                    bp_out = ptr;
                    byte_idx_out = 0;
                    return true;
                }
                if (TREE_CODE(ptr) == POINTER_PLUS_EXPR) {
                    tree base = strip(TREE_OPERAND(ptr, 0));
                    tree off = strip(fold(TREE_OPERAND(ptr, 1)));
                    if (quantum_byte_pun_pointers.count(base) && off &&
                        TREE_CODE(off) == INTEGER_CST && tree_fits_uhwi_p(off)) {
                        bp_out = base;
                        byte_idx_out = tree_to_uhwi(off);
                        return true;
                    }
                }
            }
            return false;
        };
        tree pun_bp = NULL_TREE;
        uint64_t pun_byte_idx = 0;
        if (code == MODIFY_EXPR && match_pun_target(target, pun_bp, pun_byte_idx)) {
            tree base_ptr = quantum_byte_pun_pointers.at(pun_bp);
            const auto &ref = quantum_references.at(base_ptr);
            tree elem_sz = TYPE_SIZE_UNIT(ref.element_type);
            if (elem_sz && tree_fits_uhwi_p(elem_sz) && tree_to_uhwi(elem_sz) >= 1 &&
                pun_byte_idx < tree_to_uhwi(elem_sz) && ref.leaves_per_element == 1 &&
                INTEGRAL_TYPE_P(ref.element_type)) {
                uint64_t stride = tree_to_uhwi(elem_sz);
                unsigned shift =
                    8 * (unsigned)(BYTES_BIG_ENDIAN ? (stride - 1 - pun_byte_idx) : pun_byte_idx);
                tree etype = TYPE_MAIN_VARIANT(ref.element_type);
                tree rhs_orig = TREE_OPERAND(value, 1);
                auto emit_elem_update = [&](tree elem) {
                    tree elem_val = elem;
                    tree shifted_old =
                        shift ? fold_build2_loc(at(value),
                                                RSHIFT_EXPR,
                                                etype,
                                                elem_val,
                                                build_int_cst(integer_type_node, shift))
                              : elem_val;
                    tree old_byte = fold_convert(unsigned_char_type_node, shifted_old);
                    std::map<tree, tree> empty_b;
                    tree rhs_copy = clone_quantum_tree(rhs_orig, empty_b);
                    auto sub_pun = [&](auto &self, tree node) -> tree {
                        if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
                            return node;
                        tree mbp = NULL_TREE;
                        uint64_t mb_idx = 0;
                        if (match_pun_target(node, mbp, mb_idx) && mbp == pun_bp &&
                            mb_idx == pun_byte_idx)
                            return fold_convert(TREE_TYPE(node), old_byte);
                        if (EXPR_P(node))
                            for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
                                TREE_OPERAND(node, i) = self(self, TREE_OPERAND(node, i));
                        return node;
                    };
                    tree rhs_sub = sub_pun(sub_pun, rhs_copy);
                    uint64_t mask_bits = uint64_t{0xFF} << shift;
                    tree keep_mask = build_int_cstu(etype, ~mask_bits);
                    tree cleared =
                        fold_build2_loc(at(value), BIT_AND_EXPR, etype, elem_val, keep_mask);
                    tree ins = fold_convert(etype, fold_convert(unsigned_char_type_node, rhs_sub));
                    if (shift)
                        ins = fold_build2_loc(at(value),
                                              LSHIFT_EXPR,
                                              etype,
                                              ins,
                                              build_int_cst(integer_type_node, shift));
                    tree combined = fold_build2_loc(at(value), BIT_IOR_EXPR, etype, cleared, ins);
                    return expand_quantum_program(
                        build2_loc(at(value),
                                   MODIFY_EXPR,
                                   TREE_TYPE(elem),
                                   elem,
                                   fold_convert(TREE_TYPE(elem), combined)));
                };
                if (ref.dynamic_index) {
                    tree chain = build_empty_stmt(at(value));
                    for (size_t k = ref.elements.size(); k > 0; --k) {
                        size_t idx = k - 1;
                        tree cond =
                            fold_build2_loc(at(value),
                                            EQ_EXPR,
                                            boolean_type_node,
                                            ref.dynamic_index,
                                            build_int_cstu(TREE_TYPE(ref.dynamic_index), idx));
                        chain = build3_loc(at(value),
                                           COND_EXPR,
                                           void_type_node,
                                           cond,
                                           emit_elem_update(ref.elements[idx]),
                                           chain);
                    }
                    return chain;
                }
                if (ref.offset >= 0 && (size_t)ref.offset < ref.elements.size())
                    return emit_elem_update(ref.elements[(size_t)ref.offset]);
            }
        }
        // Check while the callee's borrow scope is active, before resolving
        // a const pointer view back to its mutable caller storage.
        if (code != INIT_EXPR && readonly_quantum_access(target)) {
            error_at(at(value), "|c>: assignment cannot modify a read-only quantum borrow");
            return build_zero_cst(TREE_TYPE(value));
        }
        if ((TREE_CODE(target) == INDIRECT_REF || TREE_CODE(target) == ARRAY_REF) &&
            memory_return_in_address(TREE_OPERAND(target, 0), true)) {
            error_at(at(value),
                     "|c>: memory-return writes require a checked local destination borrow");
            return build_zero_cst(TREE_TYPE(value));
        }
        tree rhs = strip(TREE_OPERAND(value, 1));
        if (code == MODIFY_EXPR && (TREE_CODE(TREE_TYPE(target)) == RECORD_TYPE ||
                                    TREE_CODE(TREE_TYPE(target)) == UNION_TYPE)) {
            tree dst_root = NULL_TREE, src_root = NULL_TREE;
            std::string dst_prefix, src_prefix;
            if (product_path_impl(target, dst_root, dst_prefix, true) &&
                product_path_impl(rhs, src_root, src_prefix, true) &&
                TYPE_MAIN_VARIANT(TREE_TYPE(target)) == TYPE_MAIN_VARIANT(TREE_TYPE(rhs)) &&
                !readonly_quantum_access(target)) {
                std::vector<tree> dst_leaves, src_leaves;
                if (collect_product_leaves(dst_root, TREE_TYPE(target), dst_prefix, dst_leaves) &&
                    collect_product_leaves(src_root, TREE_TYPE(rhs), src_prefix, src_leaves) &&
                    dst_leaves.size() == src_leaves.size() && !dst_leaves.empty()) {
                    tree list = alloc_stmt_list();
                    for (size_t i = 0; i < dst_leaves.size(); ++i)
                        if (dst_leaves[i] != src_leaves[i])
                            append(&list,
                                   expand_quantum_program(build2_loc(at(value),
                                                                     MODIFY_EXPR,
                                                                     TREE_TYPE(dst_leaves[i]),
                                                                     dst_leaves[i],
                                                                     src_leaves[i])));
                    return list;
                }
            }
        }
        if (rhs && TREE_CODE(rhs) == CALL_EXPR) {
            tree fn = get_callee_fndecl(rhs);
            auto found = fn ? quantum_functions.find(name_of(fn)) : quantum_functions.end();
            if (found != quantum_functions.end() && found->second.owned_result) {
                if (TREE_CODE(target) == VAR_DECL &&
                    lookup_attribute("cket_quant", DECL_ATTRIBUTES(target)) &&
                    (TREE_CODE(TREE_TYPE(target)) == RECORD_TYPE ||
                     TREE_CODE(TREE_TYPE(target)) == UNION_TYPE))
                    return instantiate_quantum_call(rhs, target, false);
                tree lhs = expand_quantum_program(TREE_OPERAND(value, 0));
                if (quantum(strip(lhs)))
                    return instantiate_quantum_call(rhs, strip(lhs), false);
                TREE_OPERAND(value, 0) = lhs;
            }
        }
    }
    if (code == BIND_EXPR) {
        tree unrolled = expand_static_for_block(value);
        if (unrolled)
            return unrolled;
        BIND_EXPR_BODY(value) = expand_quantum_program(BIND_EXPR_BODY(value));
        return value;
    }
    if (code == STATEMENT_LIST) {
        std::vector<tree> stmts;
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it))
            stmts.push_back(tsi_stmt(it));
        auto extract_goto_lbl = [](tree arm, tree &lbl) -> bool {
            while (arm) {
                if (TREE_CODE(arm) == BIND_EXPR)
                    arm = BIND_EXPR_BODY(arm);
                else if (TREE_CODE(arm) == STATEMENT_LIST) {
                    tree single = NULL_TREE;
                    for (auto it = tsi_start(arm); !tsi_end_p(it); tsi_next(&it))
                        if (!empty_switch_stmt(tsi_stmt(it))) {
                            if (single)
                                return false;
                            single = tsi_stmt(it);
                        }
                    arm = single;
                } else
                    break;
            }
            if (arm && TREE_CODE(arm) == GOTO_EXPR && GOTO_DESTINATION(arm) &&
                TREE_CODE(GOTO_DESTINATION(arm)) == LABEL_DECL &&
                DECL_NAME(GOTO_DESTINATION(arm)) && !DECL_ARTIFICIAL(GOTO_DESTINATION(arm))) {
                lbl = GOTO_DESTINATION(arm);
                return true;
            }
            return false;
        };
        auto contains_goto_to = [](tree root_node, tree target_lbl) {
            auto finder = [](tree *n, int *w, void *d) -> tree {
                if (TREE_CODE(*n) == GOTO_EXPR && GOTO_DESTINATION(*n) == static_cast<tree>(d))
                    return *n;
                if (DECL_P(*n) || TYPE_P(*n))
                    *w = 0;
                return NULL_TREE;
            };
            tree p = root_node;
            return walk_tree(&p, finder, target_lbl, nullptr) != NULL_TREE;
        };
        for (size_t i = 0; i < stmts.size(); ++i) {
            tree s = stmts[i];
            if (TREE_CODE(s) != COND_EXPR || TREE_TYPE(s) != void_type_node)
                continue;
            tree cond = TREE_OPERAND(s, 0);
            if (has_quantum(cond))
                continue;
            tree lbl = NULL_TREE;
            bool goto_in_yes =
                extract_goto_lbl(TREE_OPERAND(s, 1), lbl) && empty_switch_stmt(TREE_OPERAND(s, 2));
            bool goto_in_no = !goto_in_yes && empty_switch_stmt(TREE_OPERAND(s, 1)) &&
                              extract_goto_lbl(TREE_OPERAND(s, 2), lbl);
            if (!goto_in_yes && !goto_in_no)
                continue;
            size_t label_idx = stmts.size();
            for (size_t j = i + 1; j < stmts.size(); ++j)
                if (TREE_CODE(stmts[j]) == LABEL_EXPR && LABEL_EXPR_LABEL(stmts[j]) == lbl) {
                    label_idx = j;
                    break;
                }
            if (label_idx >= stmts.size())
                continue;
            bool other_goto = false;
            for (size_t j = 0; j < stmts.size() && !other_goto; ++j)
                if (j != i && contains_goto_to(stmts[j], lbl))
                    other_goto = true;
            bool has_decl = false;
            for (size_t j = i + 1; j < label_idx && !has_decl; ++j)
                if (TREE_CODE(stmts[j]) == DECL_EXPR) {
                    tree d = DECL_EXPR_DECL(stmts[j]);
                    if (lookup_attribute("cket_quant", DECL_ATTRIBUTES(d))) {
                        has_decl = true;
                        break;
                    }
                    for (size_t k = label_idx + 1; k < stmts.size(); ++k)
                        if (references_storage(stmts[k], d)) {
                            has_decl = true;
                            break;
                        }
                }
            if (other_goto || has_decl)
                continue;
            tree skipped = alloc_stmt_list();
            for (size_t j = i + 1; j < label_idx; ++j)
                append(&skipped, stmts[j]);
            stmts[i] =
                build3_loc(at(s),
                           COND_EXPR,
                           void_type_node,
                           goto_in_yes ? fold_build1_loc(at(s),
                                                         TRUTH_NOT_EXPR,
                                                         boolean_type_node,
                                                         fold_convert(boolean_type_node, cond))
                                       : cond,
                           skipped,
                           build_empty_stmt(at(s)));
            stmts.erase(stmts.begin() + (ptrdiff_t)i + 1, stmts.begin() + (ptrdiff_t)label_idx + 1);
        }
        tree result = alloc_stmt_list();
        for (size_t i = 0; i < stmts.size(); ++i) {
            if (i + 1 < stmts.size() &&
                (TREE_CODE(stmts[i + 1]) == FOR_STMT || TREE_CODE(stmts[i + 1]) == WHILE_STMT ||
                 TREE_CODE(stmts[i + 1]) == DO_STMT)) {
                tree counter = NULL_TREE;
                if (TREE_CODE(stmts[i]) == DECL_EXPR) {
                    counter = DECL_EXPR_DECL(stmts[i]);
                } else {
                    tree init_expr = stmts[i];
                    while (init_expr &&
                           (CONVERT_EXPR_P(init_expr) || TREE_CODE(init_expr) == NON_LVALUE_EXPR ||
                            TREE_CODE(init_expr) == CLEANUP_POINT_EXPR ||
                            (TREE_CODE_CLASS(TREE_CODE(init_expr)) == tcc_statement &&
                             TREE_CODE_LENGTH(TREE_CODE(init_expr)) == 1)))
                        init_expr = TREE_OPERAND(init_expr, 0);
                    if (init_expr && TREE_CODE(init_expr) == MODIFY_EXPR)
                        counter = strip(TREE_OPERAND(init_expr, 0));
                }
                bool used_after = false;
                if (counter && TREE_CODE(counter) == VAR_DECL) {
                    for (size_t j = i + 2; j < stmts.size(); ++j)
                        if (references_storage(stmts[j], counter)) {
                            used_after = true;
                            break;
                        }
                } else {
                    used_after = true;
                }
                if (!used_after) {
                    tree unrolled = expand_static_loop_pair(stmts[i], stmts[i + 1]);
                    if (unrolled) {
                        unrolled = hoist_subexpr_statements(unrolled, &result);
                        append(&result, unrolled);
                        ++i;
                        continue;
                    }
                }
            }
            tree expanded_stmt = expand_quantum_program(stmts[i]);
            expanded_stmt = hoist_subexpr_statements(expanded_stmt, &result);
            append(&result, expanded_stmt);
        }
        return result;
    }
    if (code == SWITCH_STMT) {
        tree expanded = expand_structured_switch(value);
        if (expanded != value)
            return expand_quantum_program(expanded);
        SWITCH_STMT_COND(value) = expand_quantum_program(SWITCH_STMT_COND(value));
        SWITCH_STMT_BODY(value) = expand_quantum_program(SWITCH_STMT_BODY(value));
        return value;
    }
    if (code == DECL_EXPR) {
        tree decl = DECL_EXPR_DECL(value), type = TREE_TYPE(decl);
        tree init = strip(DECL_INITIAL(decl));
        if (TREE_CODE(decl) == VAR_DECL && !TREE_STATIC(decl) && TREE_CODE(type) == POINTER_TYPE &&
            TREE_CODE(TREE_TYPE(type)) == FUNCTION_TYPE &&
            (quantum_fn_pointer_vars.count(decl) || type_has_quant_typedef(type) ||
             (TREE_TYPE(TREE_TYPE(type)) && TYPE_VOLATILE(TREE_TYPE(TREE_TYPE(type)))))) {
            if (DECL_INITIAL(decl)) {
                std::vector<tree> targets;
                auto collect_fn_targets = [](tree *n, int *w, void *d) -> tree {
                    if (TREE_CODE(*n) == ADDR_EXPR &&
                        TREE_CODE(TREE_OPERAND(*n, 0)) == FUNCTION_DECL) {
                        tree f = TREE_OPERAND(*n, 0);
                        if (quantum_function(f)) {
                            auto &vec = *static_cast<std::vector<tree> *>(d);
                            if (std::find(vec.begin(), vec.end(), f) == vec.end())
                                vec.push_back(f);
                        }
                        *w = 0;
                    } else if (DECL_P(*n) || TYPE_P(*n)) {
                        *w = 0;
                    }
                    return NULL_TREE;
                };
                tree dinit = DECL_INITIAL(decl);
                walk_tree(&dinit, collect_fn_targets, &targets, nullptr);
                if (!targets.empty()) {
                    quantum_fn_pointer_targets[decl] = targets;
                    auto expand_without_addr = [](auto &self, tree node) -> tree {
                        if (!node || DECL_P(node) || TYPE_P(node) || CONSTANT_CLASS_P(node))
                            return node;
                        if (TREE_CODE(node) == ADDR_EXPR &&
                            TREE_CODE(TREE_OPERAND(node, 0)) == FUNCTION_DECL &&
                            quantum_function(TREE_OPERAND(node, 0)))
                            return node;
                        if (TREE_CODE(node) == CALL_EXPR)
                            return expand_quantum_program(node);
                        if (EXPR_P(node))
                            for (int i = 0; i < TREE_OPERAND_LENGTH(node); ++i)
                                TREE_OPERAND(node, i) = self(self, TREE_OPERAND(node, i));
                        return node;
                    };
                    DECL_INITIAL(decl) =
                        expand_without_addr(expand_without_addr, DECL_INITIAL(decl));
                    tree pre = alloc_stmt_list();
                    DECL_INITIAL(decl) = hoist_subexpr_statements(DECL_INITIAL(decl), &pre);
                    if (TREE_CODE(pre) == STATEMENT_LIST && !tsi_end_p(tsi_start(pre))) {
                        append(&pre, value);
                        return pre;
                    }
                    return value;
                }
            }
        }
        if (TREE_CODE(decl) == VAR_DECL && TREE_CODE(type) == POINTER_TYPE && init &&
            TREE_CODE(init) == VAR_DECL && quantum_references.count(init) &&
            TREE_CODE(TREE_TYPE(init)) == POINTER_TYPE &&
            TREE_CODE(TREE_TYPE(TREE_TYPE(init))) != VOID_TYPE &&
            !lookup_attribute("cket_quant", DECL_ATTRIBUTES(decl)) &&
            INTEGRAL_TYPE_P(TREE_TYPE(type)) && TYPE_PRECISION(TREE_TYPE(type)) == 8 &&
            TYPE_UNSIGNED(TREE_TYPE(type)) &&
            (!INTEGRAL_TYPE_P(quantum_references.at(init).element_type) ||
             TYPE_PRECISION(quantum_references.at(init).element_type) != 8)) {
            quantum_byte_pun_pointers[decl] = init;
            return build_empty_stmt(at(decl));
        }
        if (expand_heap_declaration(decl))
            return value;
        if ((quantum(decl) ||
             (lookup_attribute("cket_quant", DECL_ATTRIBUTES(decl)) &&
              (TREE_CODE(type) == RECORD_TYPE || TREE_CODE(type) == UNION_TYPE))) &&
            init && TREE_CODE(init) == CALL_EXPR) {
            tree callee_var = strip(CALL_EXPR_FN(init));
            if (callee_var && quantum_fn_pointer_targets.count(callee_var)) {
                std::vector<tree> cargs;
                for (int a = 0; a < call_expr_nargs(init); ++a)
                    cargs.push_back(CALL_EXPR_ARG(init, a));
                const auto &targets = quantum_fn_pointer_targets.at(callee_var);
                bool all_pure_value = true;
                for (tree tf : targets) {
                    auto qfn_it = quantum_functions.find(name_of(tf));
                    if (qfn_it == quantum_functions.end() || !qfn_it->second.result ||
                        qfn_it->second.owned_result) {
                        all_pure_value = false;
                        break;
                    }
                }
                if (all_pure_value) {
                    tree expr_chain = build_zero_cst(type);
                    for (auto it = targets.rbegin(); it != targets.rend(); ++it) {
                        tree tf = *it;
                        tree direct =
                            build_call_expr_loc_array(at(init),
                                                      tf,
                                                      (int)cargs.size(),
                                                      cargs.empty() ? nullptr : cargs.data());
                        tree arm = expand_quantum_program(
                            instantiate_quantum_call(direct, NULL_TREE, false));
                        tree cond = fold_build2_loc(at(init),
                                                    EQ_EXPR,
                                                    boolean_type_node,
                                                    callee_var,
                                                    build_fold_addr_expr(tf));
                        expr_chain = fold_build3_loc(
                            at(decl), COND_EXPR, type, cond, fold_convert(type, arm), expr_chain);
                    }
                    DECL_INITIAL(decl) = expr_chain;
                    return expand_quantum_program(
                        build1_loc(at(decl), DECL_EXPR, void_type_node, decl));
                }
                tree list = alloc_stmt_list();
                DECL_INITIAL(decl) =
                    (TREE_CODE(type) == RECORD_TYPE || TREE_CODE(type) == UNION_TYPE)
                        ? build_constructor(type, nullptr)
                        : build_zero_cst(type);
                append(
                    &list,
                    expand_quantum_program(build1_loc(at(decl), DECL_EXPR, void_type_node, decl)));
                tree chain = build_empty_stmt(at(decl));
                for (auto it = targets.rbegin(); it != targets.rend(); ++it) {
                    tree tf = *it;
                    tree direct = build_call_expr_loc_array(
                        at(init), tf, (int)cargs.size(), cargs.empty() ? nullptr : cargs.data());
                    auto qfn_it = quantum_functions.find(name_of(tf));
                    bool owned = qfn_it != quantum_functions.end() && qfn_it->second.owned_result;
                    tree arm = instantiate_quantum_call(direct, decl, false);
                    if (!owned)
                        arm = expand_quantum_program(
                            build2_loc(at(decl), MODIFY_EXPR, type, decl, fold_convert(type, arm)));
                    tree cond = fold_build2_loc(
                        at(decl), EQ_EXPR, boolean_type_node, callee_var, build_fold_addr_expr(tf));
                    chain = build3_loc(at(decl), COND_EXPR, void_type_node, cond, arm, chain);
                }
                append(&list, chain);
                return list;
            }
            tree fn = get_callee_fndecl(init);
            auto found = fn ? quantum_functions.find(name_of(fn)) : quantum_functions.end();
            if (found != quantum_functions.end() && found->second.owned_result)
                return instantiate_quantum_call(init, decl);
        }
        tree pointer_prefix = NULL_TREE;
        if (expand_search_pointer_borrow(decl, pointer_prefix))
            return pointer_prefix;
        if (expand_pointer_borrow(decl, pointer_prefix))
            return pointer_prefix;
        if (lookup_attribute("cket_quant", DECL_ATTRIBUTES(decl)) &&
            TREE_CODE(type) == POINTER_TYPE) {
            QuantumReference reference;
            bool ro_target = false;
            if (DECL_INITIAL(decl) && resolve_quantum_reference(DECL_INITIAL(decl), reference)) {
                ro_target = TYPE_READONLY(reference.element_type);
                for (size_t i = (size_t)reference.offset * reference.leaves_per_element;
                     i < reference.elements.size();
                     ++i)
                    if (readonly_quantum_borrows.count(reference.elements[i]) ||
                        TYPE_READONLY(TREE_TYPE(reference.elements[i])))
                        ro_target = true;
            }
            if (!DECL_INITIAL(decl) || !resolve_quantum_reference(DECL_INITIAL(decl), reference) ||
                TYPE_MAIN_VARIANT(TREE_TYPE(type)) != TYPE_MAIN_VARIANT(reference.element_type) ||
                (ro_target && !TYPE_READONLY(TREE_TYPE(type)))) {
                error_at(
                    at(decl),
                    "|c>: quantum pointer needs an initialized checked borrow of compatible quantum storage");
                return value;
            }
            if (!reference.address)
                reference.address = DECL_INITIAL(decl);
            reference.element_type = TREE_TYPE(type);
            quantum_references[decl] = reference;
            return build_empty_stmt(at(decl));
        }
        if (lookup_attribute("cket_quant", DECL_ATTRIBUTES(decl)) &&
            (TREE_CODE(type) == ARRAY_TYPE || TREE_CODE(type) == RECORD_TYPE ||
             TREE_CODE(type) == UNION_TYPE)) {
            tree list = alloc_stmt_list(), vars = NULL_TREE;
            tree initial = DECL_INITIAL(decl);
            if (initial && TREE_CODE(strip(initial)) == COMPOUND_LITERAL_EXPR) {
                tree cl = COMPOUND_LITERAL_EXPR_DECL(strip(initial));
                if (cl && DECL_INITIAL(cl))
                    initial = DECL_INITIAL(cl);
            }
            tree call = strip(initial);
            if (call && TREE_CODE(call) == CALL_EXPR &&
                standard_integer_division(get_callee_fndecl(call)))
                initial = expand_quantum_program(call);
            if (initial && TREE_CODE(initial) == STRING_CST && TREE_CODE(type) == ARRAY_TYPE &&
                INTEGRAL_TYPE_P(TREE_TYPE(type)) && TYPE_PRECISION(TREE_TYPE(type)) == 8) {
                vec<constructor_elt, va_gc> *elts = NULL;
                uint64_t count = 0;
                array_element_count(type, count);
                for (unsigned i = 0; i < (unsigned)count; ++i)
                    CONSTRUCTOR_APPEND_ELT(
                        elts,
                        size_int(i),
                        build_int_cstu(TREE_TYPE(type),
                                       i < (unsigned)TREE_STRING_LENGTH(initial)
                                           ? (unsigned char)TREE_STRING_POINTER(initial)[i]
                                           : 0));
                initial = build_constructor(type, elts);
            }
            if (initial && TREE_CODE(initial) != CONSTRUCTOR) {
                tree src_root = NULL_TREE;
                std::string src_prefix;
                if (product_path_impl(strip(initial), src_root, src_prefix, true) &&
                    TYPE_MAIN_VARIANT(TREE_TYPE(strip(initial))) == TYPE_MAIN_VARIANT(type) &&
                    !readonly_quantum_access(strip(initial))) {
                    tree moved = quantum_product_constructor(src_root, type, src_prefix);
                    if (moved)
                        initial = moved;
                }
            }
            if (initial && TREE_CODE(initial) != CONSTRUCTOR &&
                ((TREE_CODE(type) != RECORD_TYPE && TREE_CODE(type) != UNION_TYPE) ||
                 has_quantum(initial))) {
                error_at(
                    at(decl),
                    "|c>: whole quantum product assignment cannot implicitly copy storage; initialize or move individual elements");
                return value;
            }
            product_leaves(decl, type, initial, "", &list, &vars);
            if (TREE_CODE(type) == ARRAY_TYPE &&
                (!DECL_SIZE_UNIT(decl) || TREE_CODE(DECL_SIZE_UNIT(decl)) != INTEGER_CST)) {
                uint64_t nelts = 0;
                if (array_element_count(type, nelts) && nelts > 0) {
                    tree fixed = build_array_type_nelts(TREE_TYPE(type), nelts);
                    TREE_TYPE(decl) = build_qualified_type(fixed, TYPE_QUALS(type));
                    DECL_SIZE(decl) = TYPE_SIZE(fixed);
                    DECL_SIZE_UNIT(decl) = TYPE_SIZE_UNIT(fixed);
                }
            }
            DECL_INITIAL(decl) = NULL_TREE;
            return expand_quantum_program(build3(BIND_EXPR, void_type_node, vars, list, NULL_TREE));
        }
        if (TREE_CODE(decl) == VAR_DECL && !TREE_STATIC(decl) && !TREE_THIS_VOLATILE(decl) &&
            !lookup_attribute("cket_quant", DECL_ATTRIBUTES(decl)) && INTEGRAL_TYPE_P(type) &&
            init && TREE_CODE(init) == INTEGER_CST && tree_fits_uhwi_p(init)) {
            known_cpu_constants[decl] = tree_to_uhwi(init);
        }
        if (DECL_INITIAL(decl)) {
            tree pre = alloc_stmt_list();
            DECL_INITIAL(decl) =
                hoist_subexpr_statements(expand_quantum_program(DECL_INITIAL(decl)), &pre);
            if (!quantum(decl) && memory_return_address_value(DECL_INITIAL(decl)))
                error_at(
                    at(decl),
                    "|c>: quantum memory-return address requires a checked local borrow; CPU storage escape is unsupported");
            if (TREE_CODE(pre) == STATEMENT_LIST && !tsi_end_p(tsi_start(pre))) {
                append(&pre, value);
                return pre;
            }
        }
        return value;
    }
    tree heap_update = expand_heap_write(value);
    if (heap_update)
        return heap_update;
    tree heap_pointer_update = expand_heap_pointer_update(value);
    if (heap_pointer_update)
        return heap_pointer_update;
    if (TREE_CODE_CLASS(code) == tcc_comparison || code == POINTER_DIFF_EXPR) {
        tree heap_pointer = expand_heap_pointer_relation(value);
        if (heap_pointer)
            return heap_pointer;
    }
    tree search_write = expand_search_pointer_write(value);
    if (search_write)
        return search_write;
    tree indexed_write = expand_coherent_index_write(value);
    if (indexed_write)
        return indexed_write;
    if (code == POINTER_DIFF_EXPR) {
        tree search = expand_search_pointer_difference(value);
        if (search)
            return search;
        tree difference = expand_pointer_difference(value);
        if (difference)
            return difference;
        tree extra = expand_extra_stdlib_relation(value);
        if (extra)
            return extra;
    }
    if (TREE_CODE_CLASS(code) == tcc_comparison) {
        if (code == EQ_EXPR || code == NE_EXPR) {
            tree lhs = strip(TREE_OPERAND(value, 0)), rhs = strip(TREE_OPERAND(value, 1));
            auto matches_qfn_cmp = [](tree v, tree a) {
                if (!v || !quantum_fn_pointer_targets.count(v) || !a || TREE_CODE(a) != ADDR_EXPR ||
                    TREE_CODE(TREE_OPERAND(a, 0)) != FUNCTION_DECL)
                    return false;
                tree fn = TREE_OPERAND(a, 0);
                return quantum_function(fn);
            };
            if (matches_qfn_cmp(lhs, rhs) || matches_qfn_cmp(rhs, lhs))
                return value;
        }
        tree extra = expand_extra_stdlib_relation(value);
        if (extra)
            return extra;
        tree search = expand_string_search_relation(value);
        if (search)
            return search;
        search = expand_search_pointer_comparison(value);
        if (search)
            return search;
        tree pointer_relation = expand_pointer_relation(value);
        if (pointer_relation)
            return pointer_relation;
        tree expanded = expand_memory_relation(value);
        if (expanded)
            return expanded;
    }
    if (code == CALL_EXPR) {
        tree fn = get_callee_fndecl(value);
        tree heap_call = expand_heap_call(value);
        if (heap_call)
            return heap_call;
        if (!standard_string_search(fn).empty()) {
            QuantumByteRange string, pattern;
            bool quantum_input =
                resolve_byte_range(CALL_EXPR_ARG(value, 0), string) && string.quantum;
            std::string operation = standard_string_search(fn);
            if (operation == "strpbrk" || operation == "strstr")
                quantum_input |=
                    resolve_byte_range(CALL_EXPR_ARG(value, 1), pattern) && pattern.quantum;
            quantum_input |= has_quantum(CALL_EXPR_ARG(value, 0)) ||
                             has_quantum(CALL_EXPR_ARG(value, 1)) ||
                             (operation == "memchr" && call_expr_nargs(value) == 3 &&
                              has_quantum(CALL_EXPR_ARG(value, 2)));
            if (quantum_input) {
                error_at(
                    at(value),
                    "|c>: quantum search requires a direct null/address comparison or same-object subtraction; other returned pointer consumers remain pending");
                return build_zero_cst(TREE_TYPE(value));
            }
        }
        if (standard_memory_set(fn)) {
            tree expanded = expand_memory_set(value);
            if (expanded)
                return expanded;
        }
        if (standard_string_copy(fn)) {
            tree expanded = expand_string_copy(value);
            if (expanded)
                return expanded;
        }
        if (standard_string_span(fn)) {
            tree expanded = expand_string_span(value);
            if (expanded)
                return expanded;
        }
        if (standard_string_length(fn)) {
            tree expanded = expand_string_length(value);
            if (expanded)
                return expanded;
        }
        if (standard_decimal_conversion(fn)) {
            tree expanded = expand_decimal_conversion(value);
            if (expanded)
                return expanded;
        }
        if (standard_memory_compare(fn)) {
            tree expanded = expand_memory_compare(value);
            if (expanded)
                return expanded;
        }
        bool move = false;
        if (standard_memory_copy(fn, move)) {
            tree expanded = expand_memory_copy(value, move);
            if (expanded)
                return expanded;
        }
        std::string effect = intrinsic(value);
        if (effect.empty()) {
            tree extra_call = expand_extra_stdlib_call(value);
            if (extra_call)
                return extra_call;
        }
        if (effect == "reset_arg" && call_expr_nargs(value) == 2) {
            tree raw = CALL_EXPR_ARG(value, 1);
            if (readonly_quantum_access(raw)) {
                error_at(
                    at(value),
                    "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                return value;
            }
            tree inner = strip(raw);
            tree ptype = (inner && SCALAR_FLOAT_TYPE_P(TREE_TYPE(inner)))
                             ? TREE_TYPE(inner)
                             : long_long_unsigned_type_node;
            tree arg =
                (inner && SCALAR_FLOAT_TYPE_P(TREE_TYPE(inner))) ? inner : fold_convert(ptype, raw);
            tree reset_decl =
                build_fn_decl("reset", build_function_type_list(void_type_node, ptype, NULL_TREE));
            DECL_ATTRIBUTES(reset_decl) =
                tree_cons(get_identifier("cket_intrinsic"),
                          build_tree_list(NULL_TREE, build_string(6, "reset")),
                          NULL_TREE);
            value = build_call_expr_loc(at(value), reset_decl, 1, arg);
            effect = "reset";
        }
        if ((effect == "reset_product" && call_expr_nargs(value) == 1) ||
            (effect == "reset_product_arg" && call_expr_nargs(value) == 2)) {
            tree raw = CALL_EXPR_ARG(value, effect == "reset_product_arg" ? 1 : 0);
            tree arg = strip(raw);
            if (arg && TREE_CODE(arg) == ADDR_EXPR) {
                tree pointee = strip(TREE_OPERAND(arg, 0));
                if (effect == "reset_product" ||
                    (pointee && TREE_TYPE(pointee) && TREE_CODE(TREE_TYPE(pointee)) == ARRAY_TYPE))
                    arg = pointee;
            }
            if (readonly_quantum_access(raw) || readonly_quantum_access(arg)) {
                error_at(
                    at(value),
                    "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                return build_empty_stmt(at(value));
            }
            if (arg && (TREE_CODE(arg) == ARRAY_REF || TREE_CODE(arg) == INDIRECT_REF) &&
                TREE_CODE(TREE_TYPE(arg)) == RECORD_TYPE) {
                tree base_ptr = TREE_OPERAND(arg, 0);
                if (TREE_CODE(strip(base_ptr)) == POINTER_PLUS_EXPR)
                    base_ptr = TREE_OPERAND(strip(base_ptr), 0);
                tree elem_t = NULL_TREE;
                bool ro = false;
                if (heap_pointer(base_ptr, elem_t, ro) &&
                    TYPE_MAIN_VARIANT(elem_t) == TYPE_MAIN_VARIANT(TREE_TYPE(arg))) {
                    if (ro) {
                        error_at(
                            at(value),
                            "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                        return build_empty_stmt(at(value));
                    }
                    tree list = alloc_stmt_list();
                    for (tree f = TYPE_FIELDS(TREE_TYPE(arg)); f; f = DECL_CHAIN(f))
                        if (TREE_CODE(f) == FIELD_DECL) {
                            tree field_access = build3_loc(
                                at(value), COMPONENT_REF, TREE_TYPE(f), arg, f, NULL_TREE);
                            tree ptype = long_long_unsigned_type_node;
                            tree reset_decl = build_fn_decl(
                                "reset",
                                build_function_type_list(void_type_node, ptype, NULL_TREE));
                            DECL_ATTRIBUTES(reset_decl) =
                                tree_cons(get_identifier("cket_intrinsic"),
                                          build_tree_list(NULL_TREE, build_string(6, "reset")),
                                          NULL_TREE);
                            append(
                                &list,
                                expand_quantum_program(build_call_expr_loc(
                                    at(value), reset_decl, 1, fold_convert(ptype, field_access))));
                        }
                    return list;
                }
            }
            std::vector<tree> leaves;
            tree root = NULL_TREE;
            std::string prefix;
            if (!arg || !product_path_impl(arg, root, prefix, true) ||
                !collect_product_leaves(root, TREE_TYPE(arg), prefix, leaves) || leaves.empty()) {
                error_at(at(value), "|c>: measurement/reset requires available quantum storage");
                return build_empty_stmt(at(value));
            }
            for (tree leaf : leaves)
                if (readonly_quantum_borrows.count(leaf) || TYPE_READONLY(TREE_TYPE(leaf))) {
                    error_at(
                        at(value),
                        "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                    return build_empty_stmt(at(value));
                }
            tree list = alloc_stmt_list();
            for (tree leaf : leaves) {
                bool fl = SCALAR_FLOAT_TYPE_P(TREE_TYPE(leaf));
                tree ptype = fl ? TREE_TYPE(leaf) : long_long_unsigned_type_node;
                tree reset_decl = build_fn_decl(
                    "reset", build_function_type_list(void_type_node, ptype, NULL_TREE));
                DECL_ATTRIBUTES(reset_decl) =
                    tree_cons(get_identifier("cket_intrinsic"),
                              build_tree_list(NULL_TREE, build_string(6, "reset")),
                              NULL_TREE);
                tree arg_leaf = fl ? leaf : fold_convert(ptype, leaf);
                append(&list,
                       expand_quantum_program(
                           build_call_expr_loc(at(value), reset_decl, 1, arg_leaf)));
            }
            return list;
        }
        if (effect == "unsupported_measurement") {
            if (call_expr_nargs(value) == 1) {
                tree expanded_arg = expand_quantum_program(CALL_EXPR_ARG(value, 0));
                tree inner = strip(expanded_arg);
                if (quantum(inner) && supported_quantum_scalar(TREE_TYPE(inner))) {
                    tree mdecl = build_fn_decl(
                        "__cket_measure_field",
                        build_function_type_list(TREE_TYPE(inner), TREE_TYPE(inner), NULL_TREE));
                    DECL_ATTRIBUTES(mdecl) =
                        tree_cons(get_identifier("cket_intrinsic"),
                                  build_tree_list(NULL_TREE, build_string(8, "measure")),
                                  NULL_TREE);
                    return fold_convert(
                        TREE_TYPE(value),
                        expand_quantum_program(build_call_expr_loc(at(value), mdecl, 1, inner)));
                }
            }
            error_at(
                at(value),
                "|c>: measurement currently requires a supported C integer type; other encodings are pending");
            return value;
        }
        if (effect == "measure") {
            auto readonly_input = [](tree *node, int *walk, void *) -> tree {
                if (readonly_quantum_borrow_access(*node))
                    return *node;
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            tree input = CALL_EXPR_ARG(value, 0);
            if (walk_tree(&input, readonly_input, nullptr, nullptr)) {
                error_at(
                    at(value),
                    "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                return value;
            }
        }
        bool destructive = effect == "measure" || effect == "reset" || effect == "fourier" ||
                           effect == "inverse_fourier" || effect == "find" ||
                           effect == "find_known" || effect == "search";
        bool module = effect == "circuit" || effect == "inverse_circuit";
        for (int i = module ? 1 : 0; (destructive || module) && i < call_expr_nargs(value); ++i) {
            if (!module && i)
                break;
            bool ro = effect == "measure" ? readonly_quantum_borrow_access(CALL_EXPR_ARG(value, i))
                                          : readonly_quantum_access(CALL_EXPR_ARG(value, i));
            if (ro) {
                error_at(
                    at(value),
                    "|c>: this operation requires a mutable quantum borrow; const borrows cannot measure, reset or transform storage");
                return value;
            }
        }
        // Resolve aggregate arguments before borrowing scalar storage.
        if (effect.empty() && !quantum_function(fn) && !standard_scalar_absolute(fn) &&
            !standard_integer_division(fn) &&
            standard_float_math(fn, call_expr_nargs(value)).empty())
            for (int i = 0; i < call_expr_nargs(value); ++i)
                if (memory_return_in_address(CALL_EXPR_ARG(value, i), true)) {
                    error_at(at(value),
                             "|c>: quantum memory-return address cannot escape to a CPU call");
                    return build_zero_cst(TREE_TYPE(value));
                }
        tree param = fn ? DECL_ARGUMENTS(fn) : NULL_TREE;
        for (int i = 0; i < call_expr_nargs(value); ++i) {
            bool pointer_borrow = param && lookup_attribute("cket_quant", DECL_ATTRIBUTES(param)) &&
                                  TREE_CODE(TREE_TYPE(param)) == POINTER_TYPE;
            if (!pointer_borrow)
                CALL_EXPR_ARG(value, i) = expand_quantum_program(CALL_EXPR_ARG(value, i));
            if (param)
                param = DECL_CHAIN(param);
        }
        if (effect == "measure" && call_expr_nargs(value) == 1) {
            tree input = strip(CALL_EXPR_ARG(value, 0));
            if (TREE_CODE(input) == COMPOUND_EXPR &&
                discarded_memory_sequence(TREE_OPERAND(input, 0)) &&
                quantum(strip(TREE_OPERAND(input, 1)))) {
                // Observe the actual post-call owner as ordinary storage.
                // Keeping the effect outside qobserve also preserves future
                // source uses in the compiler's lifetime accounting.
                CALL_EXPR_ARG(value, 0) = TREE_OPERAND(input, 1);
                return build2_loc(
                    at(value), COMPOUND_EXPR, TREE_TYPE(value), TREE_OPERAND(input, 0), value);
            }
            if (TREE_CODE(input) == CALL_EXPR && intrinsic(input) == "superposition") {
                tree arg = CALL_EXPR_ARG(value, 0);
                tree stype = TYPE_MAIN_VARIANT(TREE_TYPE(arg));
                std::string sname = "__cket_sup_" + std::to_string(auto_clean_zeros.size());
                tree sup_temp = build_decl(at(value),
                                           VAR_DECL,
                                           get_identifier(sname.c_str()),
                                           build_qualified_type(stype, TYPE_QUAL_VOLATILE));
                DECL_CONTEXT(sup_temp) = active_function;
                DECL_ATTRIBUTES(sup_temp) =
                    tree_cons(get_identifier("cket_quant"), NULL_TREE, NULL_TREE);
                DECL_ARTIFICIAL(sup_temp) = TREE_THIS_VOLATILE(sup_temp) =
                    TREE_SIDE_EFFECTS(sup_temp) = 1;
                DECL_INITIAL(sup_temp) = arg;
                auto_clean_zeros.insert(sup_temp);
                DECL_CHAIN(sup_temp) = cpu_patch_locals;
                cpu_patch_locals = sup_temp;
                tree pre = alloc_stmt_list();
                append(&pre,
                       expand_quantum_program(
                           build1_loc(at(value), DECL_EXPR, void_type_node, sup_temp)));
                quantum_owned_subexprs.insert(pre);
                CALL_EXPR_ARG(value, 0) = fold_convert(TREE_TYPE(arg), sup_temp);
                return build2_loc(at(value), COMPOUND_EXPR, TREE_TYPE(value), pre, value);
            }
        }
        if (quantum_function(fn))
            return instantiate_quantum_call(value);
        if (standard_integer_division(fn)) {
            tree expanded = expand_integer_division(value);
            if (expanded)
                return expanded;
        }
        // These standard scalar interfaces are pure basis-value functions.
        // Recognize the actual GCC builtin or an external system declaration;
        // never rewrite a user function merely because its name matches.
        bool standard_abs = standard_scalar_absolute(fn);
        if (standard_abs && call_expr_nargs(value) == 1 && has_quantum(CALL_EXPR_ARG(value, 0)))
            return build1_loc(at(value), ABS_EXPR, TREE_TYPE(value), CALL_EXPR_ARG(value, 0));
        if (effect.empty() &&
            (standard_float_math(fn, call_expr_nargs(value)).empty() || !has_quantum(value)))
            record_classical_function_reference(fn, at(value), false);
        return value;
    }
    if (code == INDIRECT_REF) {
        tree returned = expand_memory_return_read(value);
        if (returned)
            return returned;
        tree heap = expand_heap_read(value);
        if (heap)
            return heap;
        tree search = expand_search_pointer_read(value);
        if (search)
            return search;
        tree selected = dynamic_product_access(value);
        if (selected)
            return coherent_index_read(selected);
        tree element = reference_element(value);
        if (element)
            return element;
    }
    if (code == ARRAY_REF || code == COMPONENT_REF) {
        if (code == ARRAY_REF) {
            tree base = strip(TREE_OPERAND(value, 0));
            tree idx = constant_array_index(TREE_OPERAND(value, 1));
            if (base && TREE_CODE(base) == VAR_DECL && quantum_references.count(base) && idx &&
                TREE_CODE(idx) == INTEGER_CST && tree_fits_shwi_p(idx)) {
                const auto &ref = quantum_references.at(base);
                int64_t pos = ref.offset + tree_to_shwi(idx);
                if (pos >= 0 && (size_t)pos < ref.elements.size() && ref.leaves_per_element == 1)
                    return ref.elements[(size_t)pos];
            }
            tree returned = expand_memory_return_read(value);
            if (returned)
                return returned;
        }
        tree heap = expand_heap_read(value);
        if (heap)
            return heap;
        if (code == ARRAY_REF) {
            tree search = expand_search_pointer_read(value);
            if (search)
                return search;
        }
        if (code == COMPONENT_REF) {
            tree container = strip(TREE_OPERAND(value, 0));
            while (container && TREE_CODE(container) == SAVE_EXPR)
                container = strip(TREE_OPERAND(container, 0));
            if (container && TREE_CODE(container) == CALL_EXPR &&
                standard_integer_division(get_callee_fndecl(container))) {
                tree product = expand_quantum_program(container);
                if (quantum_division_products.count(product)) {
                    tree member = constructor_element(product, TREE_OPERAND(value, 1), 0, false);
                    if (!member) {
                        error_at(at(value), "|c>: integer-division library projection is invalid");
                        return build_zero_cst(TREE_TYPE(value));
                    }
                    return member;
                }
            }
        }
        tree ucursor = value;
        if (TREE_CODE(ucursor) == ARRAY_REF &&
            TREE_CODE(TREE_OPERAND(ucursor, 0)) == COMPONENT_REF &&
            TREE_CODE(TREE_TYPE(TREE_OPERAND(TREE_OPERAND(ucursor, 0), 0))) == UNION_TYPE) {
            tree ucomp = TREE_OPERAND(ucursor, 0);
            tree union_obj = strip(TREE_OPERAND(ucomp, 0));
            tree idx = constant_array_index(TREE_OPERAND(ucursor, 1));
            tree elem_sz = TYPE_SIZE_UNIT(TREE_TYPE(ucursor));
            tree uroot = NULL_TREE;
            std::string uprefix;
            if (idx && TREE_CODE(idx) == INTEGER_CST && tree_fits_uhwi_p(idx) && elem_sz &&
                tree_fits_uhwi_p(elem_sz) && tree_to_uhwi(elem_sz) == 1 &&
                product_path_impl(union_obj, uroot, uprefix, true)) {
                uint64_t byte_off = tree_to_uhwi(idx);
                auto leaf =
                    quantum_products[uroot].find(uprefix + ".__byte" + std::to_string(byte_off));
                if (leaf != quantum_products[uroot].end())
                    return TYPE_MAIN_VARIANT(TREE_TYPE(leaf->second)) ==
                                   TYPE_MAIN_VARIANT(TREE_TYPE(value))
                               ? leaf->second
                               : fold_convert(TREE_TYPE(value), leaf->second);
            }
        } else if (code == COMPONENT_REF &&
                   TREE_CODE(TREE_TYPE(TREE_OPERAND(value, 0))) == UNION_TYPE &&
                   supported_quantum_scalar(TREE_TYPE(value))) {
            tree union_obj = strip(TREE_OPERAND(value, 0));
            tree fsz = TYPE_SIZE_UNIT(TREE_TYPE(value));
            tree uroot = NULL_TREE;
            std::string uprefix;
            if (fsz && tree_fits_uhwi_p(fsz) &&
                product_path_impl(union_obj, uroot, uprefix, true)) {
                uint64_t nbytes = tree_to_uhwi(fsz);
                tree etype = TREE_TYPE(value);
                tree combined = NULL_TREE;
                bool ok = true;
                for (uint64_t i = 0; i < nbytes; ++i) {
                    auto leaf =
                        quantum_products[uroot].find(uprefix + ".__byte" + std::to_string(i));
                    if (leaf == quantum_products[uroot].end()) {
                        ok = false;
                        break;
                    }
                    tree part = fold_convert(etype, leaf->second);
                    unsigned sh = 8 * (unsigned)(BYTES_BIG_ENDIAN ? (nbytes - 1 - i) : i);
                    if (sh)
                        part = fold_build2_loc(at(value),
                                               LSHIFT_EXPR,
                                               etype,
                                               part,
                                               build_int_cst(integer_type_node, sh));
                    combined = combined
                                   ? fold_build2_loc(at(value), BIT_IOR_EXPR, etype, combined, part)
                                   : part;
                }
                if (ok && combined)
                    return combined;
            }
        }
        tree selected = dynamic_product_access(value);
        if (selected)
            return coherent_index_read(selected);
        tree root = NULL_TREE;
        std::string path;
        if (product_path(value, root, path)) {
            auto found = quantum_products[root].find(path);
            if (found == quantum_products[root].end()) {
                error_at(at(value),
                         "|c>: quantum product index or field is outside its declared storage");
                return build_zero_cst(TREE_TYPE(value));
            }
            return TYPE_MAIN_VARIANT(TREE_TYPE(found->second)) ==
                           TYPE_MAIN_VARIANT(TREE_TYPE(value))
                       ? found->second
                       : fold_convert(TREE_TYPE(value), found->second);
        }
        if (root)
            return build_zero_cst(TREE_TYPE(value));
    }
    if (code == ADDR_EXPR && TREE_CODE(TREE_OPERAND(value, 0)) == VAR_DECL)
        known_cpu_constants.erase(TREE_OPERAND(value, 0));
    if (code == ADDR_EXPR && TREE_CODE(TREE_OPERAND(value, 0)) == FUNCTION_DECL) {
        record_classical_function_reference(TREE_OPERAND(value, 0), at(value), true);
        return value;
    }
    if (code == VAR_DECL && quantum_products.count(value))
        error_at(
            at(value),
            "|c>: quantum products cannot decay to CPU pointers or be read as a whole; access their elements");
    if (code == VAR_DECL &&
        (quantum_references.count(value) || quantum_pointer_aliases.count(value) ||
         quantum_search_pointers.count(value) || quantum_heap_pointers.count(value)))
        error_at(
            at(value),
            "|c>: quantum reference cannot escape to CPU memory or be rebound without a checked borrow");
    if (DECL_P(value) || TYPE_P(value))
        return value;
    if (code == CONSTRUCTOR) {
        unsigned i;
        tree index, element;
        FOR_EACH_CONSTRUCTOR_ELT(CONSTRUCTOR_ELTS(value), i, index, element)
        CONSTRUCTOR_ELT(value, i)->value = expand_quantum_program(element);
        (void)index;
        return value;
    }
    if (code == SAVE_EXPR) {
        auto cached = expanded_save_expr_map.find(value);
        if (cached != expanded_save_expr_map.end())
            return cached->second;
        TREE_OPERAND(value, 0) = expand_quantum_program(TREE_OPERAND(value, 0));
        // A shared quantum read can precede a later update (notably GCC's
        // Boolean postfix lowering). Preserve its once-only value snapshot.
        tree out =
            CONSTANT_CLASS_P(strip(TREE_OPERAND(value, 0))) ? fold(TREE_OPERAND(value, 0)) : value;
        expanded_save_expr_map[value] = out;
        return out;
    }
    if (code == COMPOUND_EXPR) {
        TREE_OPERAND(value, 1) = expand_quantum_program(TREE_OPERAND(value, 1));
        // GCC's C frontend inserts scalar UBSan checks before PRE_GENERICIZE.
        // They cannot read a superposed register on the CPU. Keep the typed
        // operation: the backend checks its defined quantum input domain.
        if (gcc_quantum_sanitizer_guard(TREE_OPERAND(value, 0)) &&
            has_quantum(TREE_OPERAND(value, 1)) && quantum_pure_expression(TREE_OPERAND(value, 1)))
            return TREE_OPERAND(value, 1);
        TREE_OPERAND(value, 0) = expand_quantum_program(TREE_OPERAND(value, 0));
        if (TREE_CODE(TREE_OPERAND(value, 0)) == VOID_CST ||
            CONSTANT_CLASS_P(TREE_OPERAND(value, 0)))
            return TREE_OPERAND(value, 1);
        if (has_quantum(TREE_OPERAND(value, 0)) &&
            quantum_pure_expression(TREE_OPERAND(value, 0)) &&
            (TREE_CODE(strip(TREE_OPERAND(value, 1))) == MODIFY_EXPR ||
             quantum_value_programs.count(strip(TREE_OPERAND(value, 1))) ||
             quantum_heap_updates.count(strip(TREE_OPERAND(value, 1)))))
            return TREE_OPERAND(value, 1);
        return value;
    }
    if (code == TRUTH_NOT_EXPR) {
        tree inner = strip(TREE_OPERAND(value, 0));
        auto bf = inner ? quantum_bsearch_found.find(inner) : quantum_bsearch_found.end();
        if (bf != quantum_bsearch_found.end())
            return fold_convert(
                TREE_TYPE(value),
                fold_build1_loc(at(value), TRUTH_NOT_EXPR, boolean_type_node, bf->second));
    }
    if (code == COND_EXPR) {
        tree cstripped = strip(TREE_OPERAND(value, 0));
        auto bf = cstripped ? quantum_bsearch_found.find(cstripped) : quantum_bsearch_found.end();
        if (bf != quantum_bsearch_found.end())
            TREE_OPERAND(value, 0) = bf->second;
        else
            TREE_OPERAND(value, 0) = expand_quantum_program(TREE_OPERAND(value, 0));
        tree condition = strip(TREE_OPERAND(value, 0));
        if (TREE_CODE(condition) == INTEGER_CST)
            return expand_quantum_program(TREE_OPERAND(value, integer_zerop(condition) ? 2 : 1));
        TREE_OPERAND(value, 1) = expand_quantum_program(TREE_OPERAND(value, 1));
        TREE_OPERAND(value, 2) = expand_quantum_program(TREE_OPERAND(value, 2));
        return value;
    }
    if (EXPR_P(value))
        for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
            TREE_OPERAND(value, i) = expand_quantum_program(TREE_OPERAND(value, i));
    if ((code == MODIFY_EXPR || code == INIT_EXPR) && !quantum(strip(TREE_OPERAND(value, 0))) &&
        memory_return_address_value(TREE_OPERAND(value, 1)))
        error_at(at(value),
                 "|c>: quantum memory-return address cannot escape through CPU assignment");
    if (code == RETURN_EXPR && memory_return_address_value(TREE_OPERAND(value, 0)))
        error_at(at(value),
                 "|c>: quantum memory-return address cannot escape through a CPU return");
    if (EXPR_P(value) && TREE_TYPE(value) &&
        (INTEGRAL_TYPE_P(TREE_TYPE(value)) || SCALAR_FLOAT_TYPE_P(TREE_TYPE(value))) &&
        !has_quantum(value) && quantum_pure_expression(value))
        return fold(value);
    return value;
}
