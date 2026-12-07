// Semantic analysis of genuine GCC C trees. No source/token parser exists here.
std::map<unsigned, unsigned> remaining;
std::set<tree> counted_saves;

struct SavedExpression {
    std::string text;
    std::set<unsigned> sources, parameters;
};

std::map<tree, SavedExpression> expression_saves;
std::map<tree, unsigned> cpu_parameter_ids;
std::vector<tree> cpu_parameter_values;
std::set<unsigned> active_cpu_parameters;
std::vector<SavedExpression *> pending_expression_saves;

// Serialized operands on the C++ stack still borrow their old input values.
// Keep them visible while a later sequenced effect changes a public owner.
struct PendingExpression {
    SavedExpression saved;

    PendingExpression(std::string text, const std::set<unsigned> &sources)
        : saved{std::move(text), sources, active_cpu_parameters} {
        pending_expression_saves.push_back(&saved);
    }

    PendingExpression(const PendingExpression &) = delete;
    PendingExpression &operator=(const PendingExpression &) = delete;

    ~PendingExpression() {
        gcc_assert(!pending_expression_saves.empty() && pending_expression_saves.back() == &saved);
        pending_expression_saves.pop_back();
    }

    void assign(std::string text, const std::set<unsigned> &sources) {
        saved.text = std::move(text);
        saved.sources.insert(sources.begin(), sources.end());
        saved.parameters.insert(active_cpu_parameters.begin(), active_cpu_parameters.end());
    }

    std::string finish(std::set<unsigned> &sources) {
        sources.insert(saved.sources.begin(), saved.sources.end());
        active_cpu_parameters.insert(saved.parameters.begin(), saved.parameters.end());
        return saved.text;
    }
};

std::set<tree> cpu_library_saves;
std::set<tree> cpu_byte_saves;
unsigned coherent_expression_depth = 0;
unsigned lazy_effect_depth = 0;

// Reads already serialized for a value must survive any later effect in that
// expression. They borrow the old owner until the consuming circuit is emitted.
struct ExpressionFrame {
    tree *prefix;
    std::set<unsigned> reads;
};

std::vector<ExpressionFrame *> expression_frames;
std::vector<std::pair<unsigned, unsigned>> controls;
unsigned dynamic_depth = 0;
unsigned runtime_memory_depth = 0;

struct CpuBranch {
    std::vector<std::string> operations;
    std::vector<tree> prefix;
    std::set<unsigned> incoming, allocations, retained;
};

std::vector<CpuBranch *> cpu_branches;
tree cpu_patch_locals = NULL_TREE;
size_t embedded_module_bytes = 0;
tree apply_fn = NULL_TREE, apply_arg_fn = NULL_TREE;
tree apply_values_fn = NULL_TREE;
tree read_byte_fn = NULL_TREE;
tree apply_phase_fn = NULL_TREE;
tree apply_index_fn = NULL_TREE;
tree observe_fn = NULL_TREE;
tree lower_node(tree value);
bool gcc_quantum_sanitizer_guard(tree value);
bool quantum_pure_expression(tree value);
std::string standard_ctype(tree call);
std::string standard_float_math(tree fn, int nargs);
std::string cpu_indexed_expression(tree selection, std::set<unsigned> &deps);
std::string heap_expression(tree selection, std::set<unsigned> &deps);
std::string heap_byte_expression(tree selection, std::set<unsigned> &deps);
tree lower_heap_effect(tree marker);
tree lower_native_memory(tree marker);
std::string heap_effect_expression(tree marker, std::set<unsigned> &deps);
tree lower_heap_channel(tree call);
tree clone_quantum_tree(tree value, std::map<tree, tree> &bindings);

tree selected_storage(tree value) {
    value = strip(value);
    while (value && TREE_CODE(value) == SAVE_EXPR)
        value = strip(TREE_OPERAND(value, 0));
    return value && quantum_indexed_accesses.count(value) ? value : NULL_TREE;
}

bool same_selected_storage(tree value, tree selection) {
    tree other = selected_storage(value);
    if (!other)
        return false;
    if (other == selection)
        return true;
    const auto &a = quantum_indexed_accesses.at(other), &b = quantum_indexed_accesses.at(selection);
    tree ai = a.index, bi = b.index;
    // Independent pure index evaluations can select the same storage. GCC
    // deliberately treats distinct SAVE_EXPR nodes as unequal; inspect their
    // operands only when doing so cannot merge observable CPU effects.
    while (TREE_CODE(ai) == SAVE_EXPR && !TREE_SIDE_EFFECTS(TREE_OPERAND(ai, 0)))
        ai = TREE_OPERAND(ai, 0);
    while (TREE_CODE(bi) == SAVE_EXPR && !TREE_SIDE_EFFECTS(TREE_OPERAND(bi, 0)))
        bi = TREE_OPERAND(bi, 0);
    return a.elements == b.elements && operand_equal_p(ai, bi, 0);
}

tree indexed_delta(tree value, tree selection, unsigned width, bool xor_update) {
    if (TREE_CODE(value) == SAVE_EXPR)
        return indexed_delta(TREE_OPERAND(value, 0), selection, width, xor_update);
    if (CONVERT_EXPR_P(value) || TREE_CODE(value) == NON_LVALUE_EXPR) {
        if (!INTEGRAL_TYPE_P(TREE_TYPE(value)) || TYPE_PRECISION(TREE_TYPE(value)) < width)
            return NULL_TREE;
        tree inner = indexed_delta(TREE_OPERAND(value, 0), selection, width, xor_update);
        // These conversions preserve all target bits. Keep the offset in
        // unsigned arithmetic so reassociation cannot introduce signed UB.
        return inner;
    }
    if (same_selected_storage(value, selection))
        return build_zero_cst(long_long_unsigned_type_node);
    auto code = TREE_CODE(value);
    if (xor_update ? code != BIT_XOR_EXPR : code != PLUS_EXPR && code != MINUS_EXPR)
        return NULL_TREE;
    tree a = TREE_OPERAND(value, 0), b = TREE_OPERAND(value, 1),
         delta = indexed_delta(a, selection, width, xor_update);
    if (delta && !has_quantum(b))
        return fold_build2(code,
                           long_long_unsigned_type_node,
                           delta,
                           fold_convert(long_long_unsigned_type_node, b));
    if (code == MINUS_EXPR || has_quantum(a))
        return NULL_TREE;
    delta = indexed_delta(b, selection, width, xor_update);
    return delta ? fold_build2(code,
                               long_long_unsigned_type_node,
                               fold_convert(long_long_unsigned_type_node, a),
                               delta)
                 : NULL_TREE;
}

std::string control_json() {
    std::string result = ",\"controls\":[";
    for (size_t i = 0; i < controls.size(); ++i) {
        if (i)
            result += ',';
        result += "{\"id\":" + std::to_string(controls[i].first) +
                  ",\"value\":" + std::to_string(controls[i].second) + '}';
    }
    return result + ']';
}

// A pure CPU load must not touch its address when the existing quantum
// controls are provably inactive. The runtime query uses only saved value
// and epoch certificates. Unknown support stays possible, without observing
// amplitudes or measuring a control.
bool pure_cpu_capture(tree value) {
    if (!value || has_quantum(value))
        return false;
    tree source = value;
    while (CONVERT_EXPR_P(source) || TREE_CODE(source) == NON_LVALUE_EXPR ||
           TREE_CODE(source) == SAVE_EXPR)
        source = TREE_OPERAND(source, 0);
    // Taking a CPU object's address does not read its payload. Effects in
    // an address/index still prevent capture under coherent control.
    return (TREE_CODE(source) == ADDR_EXPR && !TREE_SIDE_EFFECTS(source)) ||
           quantum_pure_expression(value);
}

// A private CPU scalar can select gates and count classical iterations, but
// cannot record which quantum branch ran. Every write must remain in the
// quantum branch where the scalar was declared. Addresses may not escape.
void discover_coherent_cpu_locals(tree body) {
    auto declarations = [](tree *node, int *walk, void *) -> tree {
        if (TREE_CODE(*node) == DECL_EXPR) {
            tree decl = DECL_EXPR_DECL(*node);
            if (TREE_CODE(decl) == VAR_DECL && DECL_CONTEXT(decl) == active_function &&
                !TREE_STATIC(decl) && !DECL_EXTERNAL(decl) && !TREE_ADDRESSABLE(decl) &&
                !TREE_THIS_VOLATILE(decl) && INTEGRAL_TYPE_P(TREE_TYPE(decl)) &&
                !TYPE_VOLATILE(TREE_TYPE(decl)) && !TYPE_ATOMIC(TREE_TYPE(decl)) &&
                !quantum(decl) && !procedure_cpu_flags.count(decl) && DECL_INITIAL(decl) &&
                pure_cpu_capture(DECL_INITIAL(decl)) &&
                !lookup_attribute("cleanup", DECL_ATTRIBUTES(decl)))
                coherent_cpu_locals.insert(decl);
        }
        if (DECL_P(*node) || TYPE_P(*node))
            *walk = 0;
        return NULL_TREE;
    };
    walk_tree_without_duplicates(&body, declarations, nullptr);

    struct Inspect {
        using Frame = std::vector<std::pair<tree, unsigned>>;
        Frame frame;
        std::map<tree, Frame> declared;
        std::set<tree> invalid;

        bool visit(tree value, bool statement) {
            if (!value || DECL_P(value) || TYPE_P(value) || CONSTANT_CLASS_P(value))
                return false;
            auto code = TREE_CODE(value);
            if (code == BIND_EXPR)
                return visit(BIND_EXPR_BODY(value), true);
            if (code == STATEMENT_LIST) {
                bool needed = false;
                for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it))
                    needed |= visit(tsi_stmt(it), true);
                return needed;
            }
            if (code == DECL_EXPR) {
                tree decl = DECL_EXPR_DECL(value);
                if (coherent_cpu_locals.count(decl))
                    declared[decl] = frame;
                visit(DECL_INITIAL(decl), false);
                return false;
            }
            if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
                visit(TREE_OPERAND(value, 0), false);
                bool quantum_branch = has_quantum(TREE_OPERAND(value, 0));
                bool needed = false;
                for (unsigned arm = 1; arm <= 2; ++arm) {
                    if (quantum_branch)
                        frame.emplace_back(value, arm);
                    needed |= visit(TREE_OPERAND(value, arm), true);
                    if (quantum_branch)
                        frame.pop_back();
                }
                if (needed && !quantum_branch)
                    coherent_cpu_branches.insert(value);
                return needed;
            }
            if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT) {
                if (code == FOR_STMT)
                    visit(FOR_INIT_STMT(value), true);
                tree condition = code == WHILE_STMT ? WHILE_COND(value)
                                 : code == DO_STMT  ? DO_COND(value)
                                                    : FOR_COND(value);
                visit(condition, false);
                visit(code == WHILE_STMT ? WHILE_BODY(value)
                      : code == DO_STMT  ? DO_BODY(value)
                                         : FOR_BODY(value),
                      true);
                if (code == FOR_STMT)
                    visit(FOR_EXPR(value), true);
                if (!has_quantum(condition) && (!condition || pure_cpu_capture(condition)))
                    coherent_cpu_loops.insert(value);
                return true;
            }
            bool needed = false;
            if (code == MODIFY_EXPR || code == INIT_EXPR || code == PREINCREMENT_EXPR ||
                code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
                code == POSTDECREMENT_EXPR) {
                tree target = strip(TREE_OPERAND(value, 0));
                if (coherent_cpu_locals.count(target)) {
                    auto local = declared.find(target);
                    bool pure = code != MODIFY_EXPR && code != INIT_EXPR
                                    ? true
                                    : pure_cpu_capture(TREE_OPERAND(value, 1));
                    if (!statement || local == declared.end() || local->second != frame || !pure)
                        invalid.insert(target);
                    else {
                        coherent_cpu_updates[value] = target;
                        needed = true;
                    }
                }
            }
            if (code == ADDR_EXPR) {
                tree target = TREE_OPERAND(value, 0);
                auto escape = [](tree *node, int *walk, void *data) -> tree {
                    if (DECL_P(*node)) {
                        static_cast<Inspect *>(data)->invalid.insert(*node);
                        *walk = 0;
                    } else if (TYPE_P(*node))
                        *walk = 0;
                    return NULL_TREE;
                };
                walk_tree_without_duplicates(&target, escape, this);
            }

            // Let GCC enumerate variable-arity children without treating a
            // nested expression update as a complete CPU statement.
            struct Children {
                Inspect *self;
                bool first = true;
                bool needed = false;
            } children{this};

            auto descend = [](tree *node, int *walk, void *data) -> tree {
                auto &state = *static_cast<Children *>(data);
                if (state.first)
                    state.first = false;
                else {
                    state.needed |= state.self->visit(*node, false);
                    *walk = 0;
                }
                return NULL_TREE;
            };
            walk_tree(&value, descend, &children, nullptr);
            return needed || children.needed;
        }
    } inspect;

    inspect.visit(body, true);
    for (tree decl : inspect.invalid)
        coherent_cpu_locals.erase(decl);
}

tree coherent_cpu_enabled(location_t loc) {
    std::string envelope = "{\"op\":\"qphase\",\"angle\":0" + control_json() + '}';
    tree query = build_fn_decl("__cket_controls_possible",
                               build_function_type_list(long_long_unsigned_type_node,
                                                        build_pointer_type(char_type_node),
                                                        NULL_TREE));
    TREE_PUBLIC(query) = DECL_EXTERNAL(query) = DECL_ARTIFICIAL(query) = 1;
    return fold_convert(
        boolean_type_node,
        build_call_expr_loc(
            loc, query, 1, build_string_literal(envelope.size() + 1, envelope.c_str())));
}

tree guarded_cpu_binding(tree value, location_t loc, bool lower = true, bool predicate = false) {
    predicate |= cpu_argument_captures.count(value);
    auto memory = [](tree *node, int *walk, void *) -> tree {
        if (DECL_P(*node) || TYPE_P(*node)) {
            *walk = 0;
            return NULL_TREE;
        }
        if (cpu_byte_saves.count(*node))
            return *node;
        if (TREE_CODE_CLASS(TREE_CODE(*node)) == tcc_reference)
            return *node;
        return NULL_TREE;
    };
    tree probe = value;
    bool load = walk_tree_without_duplicates(&probe, memory, nullptr);
    if (controls.empty() || (!load && !predicate) || has_quantum(value) ||
        !(predicate ? pure_cpu_capture(value) : quantum_pure_expression(value)))
        return lower ? lower_node(value) : value;
    // Leave GCC's own CPU address/UBSan tree inside the selected C arm.
    // The false arm substitutes a value used only by an inactive operation.
    tree guarded = build3_loc(loc,
                              COND_EXPR,
                              TREE_TYPE(value),
                              coherent_cpu_enabled(loc),
                              value,
                              build_zero_cst(TREE_TYPE(value)));
    // CPU branch choices and SAVE_EXPR operands may share this tree. Its
    // original expression was checked above; keep the generated query opaque
    // on later visits rather than treating it as an arbitrary user call.
    cpu_guarded_captures.insert(guarded);
    return guarded;
}

tree emit_operation(std::string operation, location_t loc, tree argument = NULL_TREE) {
    if (dynamic_depth > cpu_branches.size() && operation.compare(0, 14, "{\"op\":\"qalloc\"") == 0)
        operation.replace(7, 6, "qslot");
    if (!active_cpu_parameters.empty()) {
        std::set<unsigned> parameters;
        parameters.swap(active_cpu_parameters);
        if (argument || parameters.size() > 128) {
            error_at(loc, "|c>: CPU expression binding exceeds its checked operation budget");
            return build_zero_cst(long_long_unsigned_type_node);
        }
        std::string descriptors = "[";
        std::vector<tree> values;
        for (unsigned id : parameters) {
            tree value = cpu_parameter_values.at(id);
            tree type = TREE_TYPE(value);
            bool fl = SCALAR_FLOAT_TYPE_P(type);
            if (!values.empty())
                descriptors += ',';
            descriptors += "{\"id\":" + std::to_string(id) +
                           ",\"bits\":" + std::to_string(TYPE_PRECISION(type)) +
                           ",\"signed\":" + (fl || TYPE_UNSIGNED(type) ? "false" : "true") +
                           (fl ? ",\"float\":true" : "") + '}';
            tree bound = guarded_cpu_binding(value, loc);
            if (fl) {
                tree bits_type =
                    TYPE_PRECISION(type) == 32 ? unsigned_type_node : long_long_unsigned_type_node;
                bound = build1_loc(loc, VIEW_CONVERT_EXPR, bits_type, bound);
            }
            values.push_back(fold_convert(long_long_unsigned_type_node, bound));
        }
        operation = "{\"op\":\"qbind\",\"instruction\":" + operation +
                    ",\"parameters\":" + descriptors + "]}";
        instructions.push_back(operation);
        if (!apply_values_fn) {
            apply_values_fn =
                build_fn_decl("__cket_apply_values",
                              build_varargs_function_type_list(long_long_unsigned_type_node,
                                                               build_pointer_type(char_type_node),
                                                               long_long_unsigned_type_node,
                                                               NULL_TREE));
            TREE_PUBLIC(apply_values_fn) = DECL_EXTERNAL(apply_values_fn) =
                DECL_ARTIFICIAL(apply_values_fn) = 1;
        }
        std::vector<tree> arguments = {
            build_string_literal(operation.size() + 1, operation.c_str()), constant(values.size())};
        arguments.insert(arguments.end(), values.begin(), values.end());
        return build_call_expr_loc_array(loc, apply_values_fn, arguments.size(), arguments.data());
    }
    instructions.push_back(operation);
    tree &fn = argument ? apply_arg_fn : apply_fn;
    if (!fn) {
        tree args = tree_cons(NULL_TREE, void_type_node, NULL_TREE);
        if (argument)
            args = tree_cons(NULL_TREE, long_long_unsigned_type_node, args);
        args = tree_cons(NULL_TREE, build_pointer_type(char_type_node), args);
        fn = build_fn_decl(argument ? "__cket_apply_arg" : "__cket_apply",
                           build_function_type(long_long_unsigned_type_node, args));
        TREE_PUBLIC(fn) = DECL_EXTERNAL(fn) = DECL_ARTIFICIAL(fn) = 1;
    }
    tree text = build_string_literal(operation.size() + 1, operation.c_str());
    return argument ? build_call_expr_loc(loc,
                                          fn,
                                          2,
                                          text,
                                          fold_convert(long_long_unsigned_type_node,
                                                       guarded_cpu_binding(argument, loc, false)))
                    : build_call_expr_loc(loc, fn, 1, text);
}

// Storage for either CPU arm exists cleanly before dispatch. Only the selected
// arm computes values; inactive storage is never a measurement or reset.
tree emit_cpu_storage(std::string operation, location_t loc, unsigned id, bool allocation) {
    if (cpu_branches.empty() || dynamic_depth > cpu_branches.size())
        return emit_operation(operation, loc);
    auto &branch = *cpu_branches.front();
    // A nested join creates its owner only on the executed CPU path. Retain
    // that owner in the branch instead of using it before dispatch.
    if (!allocation && !branch.incoming.count(id) && !branch.allocations.count(id))
        return emit_operation(operation, loc);
    if (!(allocation ? branch.allocations : branch.retained).insert(id).second)
        return NULL_TREE;
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    tree call = emit_operation(operation, loc);
    instructions.pop_back();
    branch.operations.push_back(operation);
    branch.prefix.push_back(call);
    if (allocation) {
        std::string prepare =
            "{\"op\":\"qprepare\",\"id\":" + std::to_string(id) + ",\"lower\":0,\"upper\":0}";
        tree zero = emit_operation(prepare, loc);
        instructions.pop_back();
        branch.operations.push_back(prepare);
        branch.prefix.push_back(zero);
    }
    active_cpu_parameters.swap(parameters);
    return NULL_TREE;
}

void append(tree *list, tree value) {
    if (value)
        append_to_statement_list(value, list);
}

tree quantum_use(tree *node, int *walk, void *) {
    if (quantum_native_memory.count(*node)) {
        // The effect changes quantum storage, but its result is the classical
        // destination address. Do not classify that address as a quantum bit.
        *walk = 0;
        return NULL_TREE;
    }
    if (quantum_heap_accesses.count(*node) || quantum_heap_byte_reads.count(*node) ||
        quantum_heap_updates.count(*node) || quantum_indexed_accesses.count(*node) ||
        quantum_coherent_accesses.count(*node) || quantum_memory_copies.count(*node) ||
        quantum_value_programs.count(*node) || quantum_memory_sets.count(*node))
        return *node;
    if (quantum(*node))
        return *node;
    if (DECL_P(*node) || TYPE_P(*node) ||
        (TREE_CODE(*node) == CALL_EXPR &&
         (intrinsic(*node) == "measure" || intrinsic(*node) == "search")))
        *walk = 0;
    return NULL_TREE;
}

bool has_quantum(tree value) {
    return value && walk_tree(&value, quantum_use, nullptr, nullptr);
}

tree count_uses(tree *node, int *walk, void *) {
    tree value = *node;
    if (TREE_CODE(value) == SAVE_EXPR && !counted_saves.insert(value).second) {
        // GCC shares this node to guarantee exactly one evaluation. Counting
        // each reference would keep already-reset storage artificially live.
        *walk = 0;
    } else if (TREE_CODE(value) == BIND_EXPR) {
        *walk = 0;
        walk_tree(&BIND_EXPR_BODY(value), count_uses, nullptr, nullptr);
    } else if (TREE_CODE(value) == DECL_EXPR) {
        *walk = 0;
        tree decl = DECL_EXPR_DECL(value);
        if (DECL_INITIAL(decl))
            walk_tree(&DECL_INITIAL(decl), count_uses, nullptr, nullptr);
    } else if (quantum_indexed_accesses.count(value)) {
        for (tree storage : quantum_indexed_accesses.at(value).elements)
            ++remaining[variables.at(storage).id];
        *walk = 0;
        tree index = quantum_indexed_accesses.at(value).index;
        walk_tree(&index, count_uses, nullptr, nullptr);
    } else if (quantum(value)) {
        ++remaining[variables.at(value).id];
        *walk = 0;
    } else if (DECL_P(value) || TYPE_P(value))
        *walk = 0;
    return NULL_TREE;
}

void consume(Variable &var) {
    if (remaining[var.id])
        --remaining[var.id];
}

void taint_uniform(unsigned id, std::set<unsigned> &visited) {
    if (!visited.insert(id).second)
        return;
    for (auto &entry : variables)
        if (entry.second.id == id) {
            entry.second.pristine_uniform = false;
            for (unsigned parent : entry.second.dependencies)
                taint_uniform(parent, visited);
        }
}

void taint_uniform(unsigned id) {
    std::set<unsigned> visited;
    taint_uniform(id, visited);
}

std::string type_json(tree type) {
    if (!type)
        return ",\"bits\":1,\"signed\":false";
    if (SCALAR_FLOAT_TYPE_P(type))
        return ",\"bits\":" + std::to_string(TYPE_PRECISION(type)) +
               ",\"signed\":false,\"float\":true";
    if (!INTEGRAL_TYPE_P(type))
        return ",\"bits\":1,\"signed\":false";
    return ",\"bits\":" + std::to_string(TYPE_PRECISION(type)) +
           ",\"signed\":" + (TYPE_UNSIGNED(type) ? "false" : "true");
}

std::string cpu_parameter(tree value) {
    auto found = cpu_parameter_ids.find(value);
    if (found == cpu_parameter_ids.end()) {
        unsigned id = cpu_parameter_values.size();
        cpu_parameter_values.push_back(value);
        found = cpu_parameter_ids.emplace(value, id).first;
    }
    active_cpu_parameters.insert(found->second);
    return "{\"op\":\"parameter\",\"id\":" + std::to_string(found->second) +
           type_json(TREE_TYPE(value)) + '}';
}

std::string register_expression(const Variable &var) {
    unsigned active = var.is_float ? var.width : 0;
    if (!var.is_float)
        for (uint64_t value = var.range_max; value; value >>= 1)
            ++active;
    // Native CPU arms start from their incoming state, but structural QIR
    // validation visits both arms. Do not export path-local range/known-value
    // certificates as unconditional facts about that serialized traversal.
    bool conditional = !cpu_branches.empty();
    if (conditional)
        active = var.width;
    return "{\"op\":\"reg\",\"id\":" + std::to_string(var.id) +
           ",\"bits\":" + std::to_string(var.width) +
           ",\"signed\":" + (var.is_signed ? "true" : "false") +
           (var.is_float ? ",\"float\":true" : "") + ",\"active\":" + std::to_string(active) +
           (var.basis_known && !conditional
                ? ",\"known\":" + std::to_string(mask_to_width(var.lower, var.width))
                : "") +
           '}';
}

struct QuantumAccesses {
    std::set<tree> reads, writes;
};

std::map<tree, std::set<tree>> quantum_snapshot_updates;

QuantumAccesses quantum_accesses(tree value, bool sequencing = false) {
    QuantumAccesses result;
    std::vector<tree> pending{value};
    std::set<tree> visited;
    while (!pending.empty()) {
        tree current = pending.back();
        pending.pop_back();
        if (!current || !visited.insert(current).second)
            continue;
        if (quantum(current)) {
            result.reads.insert(current);
            continue;
        }
        if (quantum_heap_accesses.count(current)) {
            // Runtime aliases can share a heap. Until two accesses have a
            // proven disjoint-address contract, treat their payload as shared.
            result.reads.insert(get_identifier("__cket_heap_payload"));
            pending.push_back(quantum_heap_accesses.at(current).index);
            continue;
        }
        if (quantum_heap_byte_reads.count(current)) {
            result.reads.insert(get_identifier("__cket_heap_payload"));
            continue;
        }
        if (quantum_heap_updates.count(current)) {
            const auto &update = quantum_heap_updates.at(current);
            result.writes.insert(get_identifier("__cket_heap_payload"));
            pending.push_back(update.target.index);
            pending.push_back(update.value);
            continue;
        }
        if (quantum_native_memory.count(current)) {
            const auto &memory = quantum_native_memory.at(current);
            result.writes.insert(get_identifier("__cket_heap_payload"));
            if (memory.mode != "set")
                result.reads.insert(get_identifier("__cket_heap_payload"));
            else
                pending.push_back(memory.source);
            pending.insert(pending.end(), memory.bytes.begin(), memory.bytes.end());
            if (memory.fixed_output)
                pending.push_back(memory.fixed_output);
            continue;
        }
        if (quantum_indexed_accesses.count(current)) {
            const auto &access = quantum_indexed_accesses.at(current);
            result.reads.insert(access.elements.begin(), access.elements.end());
            pending.push_back(access.index);
            continue;
        }
        if (quantum_memory_sets.count(current)) {
            const auto &operation = quantum_memory_sets.at(current);
            pending.push_back(operation.fill);
            for (const auto &entry : operation.elements)
                result.writes.insert(entry.first);
            continue;
        }
        if (DECL_P(current) || TYPE_P(current) || !EXPR_P(current))
            continue;
        auto code = TREE_CODE(current);
        if (sequencing && code == SAVE_EXPR) {
            auto saved = quantum_snapshot_updates.find(current);
            if (saved != quantum_snapshot_updates.end())
                result.writes.insert(saved->second.begin(), saved->second.end());
        }
        bool update = code == MODIFY_EXPR || code == INIT_EXPR || code == PREINCREMENT_EXPR ||
                      code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
                      code == POSTDECREMENT_EXPR;
        tree target = update ? strip(TREE_OPERAND(current, 0)) : NULL_TREE;
        if (target && quantum(target))
            result.writes.insert(target);
        tree indexed_target = target ? selected_storage(target) : NULL_TREE;
        if (indexed_target) {
            const auto &elements = quantum_indexed_accesses.at(indexed_target).elements;
            result.writes.insert(elements.begin(), elements.end());
        }
        for (int i = 0; i < TREE_OPERAND_LENGTH(current); ++i) {
            // Assignment's lvalue occurrence is not a value read. Its RHS
            // contains the actual read for compound assignments.
            if (!i && (code == MODIFY_EXPR || code == INIT_EXPR) &&
                (quantum(target) || indexed_target))
                continue;
            pending.push_back(TREE_OPERAND(current, i));
        }
    }
    return result;
}

bool conflicting_accesses(const QuantumAccesses &a, const QuantumAccesses &b) {
    for (tree target : a.writes)
        if (b.writes.count(target) || b.reads.count(target))
            return true;
    for (tree target : b.writes)
        if (a.reads.count(target))
            return true;
    return false;
}

bool ambiguous_heap_accesses(const QuantumAccesses &a, const QuantumAccesses &b) {
    tree key = get_identifier("__cket_heap_payload");
    return (a.writes.count(key) && (b.reads.count(key) || b.writes.count(key))) ||
           (b.writes.count(key) && a.reads.count(key));
}

tree collect_quantum_snapshots(tree *node, int *walk, void *data) {
    auto &saved = *static_cast<std::set<tree> *>(data);
    if (DECL_P(*node) || TYPE_P(*node)) {
        *walk = 0;
        return NULL_TREE;
    }
    if (TREE_CODE(*node) == DECL_EXPR) {
        *walk = 0;
        tree decl = DECL_EXPR_DECL(*node);
        if (DECL_INITIAL(decl))
            walk_tree(&DECL_INITIAL(decl), collect_quantum_snapshots, data, nullptr);
        return NULL_TREE;
    }
    if (TREE_CODE(*node) == COMPOUND_EXPR) {
        auto writes = quantum_accesses(TREE_OPERAND(*node, 0)).writes;

        struct Search {
            std::set<tree> &saved;
            const std::set<tree> &writes;
        } search{saved, writes};

        auto find_saved = [](tree *candidate, int *descend, void *context) -> tree {
            auto &search = *static_cast<Search *>(context);
            if (DECL_P(*candidate) || TYPE_P(*candidate))
                *descend = 0;
            if (TREE_CODE(*candidate) == SAVE_EXPR) {
                auto reads = quantum_accesses(TREE_OPERAND(*candidate, 0)).reads;
                for (tree source : reads)
                    if (search.writes.count(source)) {
                        search.saved.insert(*candidate);
                        quantum_snapshot_updates[*candidate].insert(source);
                    }
            }
            return NULL_TREE;
        };
        tree right = TREE_OPERAND(*node, 1);
        walk_tree(&right, find_saved, &search, nullptr);
    }
    return NULL_TREE;
}

tree normalize_quantum_save(tree *node, int *walk, void *data) {
    if (DECL_P(*node) || TYPE_P(*node))
        *walk = 0;
    if (TREE_CODE(*node) == DECL_EXPR) {
        *walk = 0;
        tree decl = DECL_EXPR_DECL(*node);
        if (DECL_INITIAL(decl))
            walk_tree(&DECL_INITIAL(decl), normalize_quantum_save, data, nullptr);
        return NULL_TREE;
    }
    if (TREE_CODE(*node) == SAVE_EXPR && !static_cast<std::set<tree> *>(data)->count(*node) &&
        has_quantum(TREE_OPERAND(*node, 0)) && quantum_pure_expression(TREE_OPERAND(*node, 0)))
        *node = TREE_OPERAND(*node, 0);
    return NULL_TREE;
}

tree normalize_quantum_saves(tree value) {
    std::set<tree> snapshots;
    quantum_snapshot_updates.clear();
    walk_tree(&value, collect_quantum_snapshots, &snapshots, nullptr);
    walk_tree(&value, normalize_quantum_save, &snapshots, nullptr);
    return value;
}

std::string lazy_quantum_expression(tree value, std::set<unsigned> &deps);
std::string expression(tree value, std::set<unsigned> &deps);

std::string ctype_expression(tree call, const std::string &name, std::set<unsigned> &deps) {
    if (call_expr_nargs(call) != 1 || CHAR_BIT != 8 || EOF != -1 || 'A' != 65 || 'a' != 97 ||
        TYPE_PRECISION(integer_type_node) != 32) {
        error_at(at(call),
                 "|c>: quantum ctype currently requires the ASCII, 8-bit-byte, 32-bit-int profile");
        return "{}";
    }
    if (expression_frames.empty()) {
        error_at(at(call), "|c>: quantum ctype requires a scheduled expression consumer");
        return "{}";
    }
    // Capture the effective locale without changing it. Saved inverses retain
    // the bound profile instead of consulting subsequently changed libc state.
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    append(expression_frames.back()->prefix,
           emit_operation("{\"op\":\"ctype_capture\"}", at(call)));
    active_cpu_parameters.swap(parameters);
    return "{\"op\":" + json("ctype_" + name) + type_json(integer_type_node) +
           ",\"profile\":\"current\",\"args\":[" +
           expression(fold_convert(integer_type_node, CALL_EXPR_ARG(call, 0)), deps) + "]}";
}

// This predicate is used only for an explicitly discarded comma operand.
// A real return-pointer consumer still needs the checked quantum pointer ABI.
bool discarded_memory_sequence(tree value) {
    value = strip(value);
    if (!value)
        return false;
    if (quantum_heap_updates.count(value) || quantum_native_memory.count(value) ||
        quantum_memory_sets.count(value) || quantum_memory_copies.count(value) ||
        quantum_value_programs.count(value))
        return true;
    return TREE_CODE(value) == COMPOUND_EXPR && discarded_memory_sequence(TREE_OPERAND(value, 0)) &&
           discarded_memory_sequence(TREE_OPERAND(value, 1));
}

tree lower_discarded_memory_sequence(tree value) {
    value = strip(value);
    if (TREE_CODE(value) != COMPOUND_EXPR)
        return lower_node(value);
    tree list = alloc_stmt_list();
    append(&list, lower_discarded_memory_sequence(TREE_OPERAND(value, 0)));
    append(&list, lower_discarded_memory_sequence(TREE_OPERAND(value, 1)));
    return list;
}

// Snapshot pure CPU scalar reads once, including the array/field/pointer
// lvalues already supported by the classical binding ABI. Their ordinary
// storage must be valid when constructing the circuit; conditional lifetime
// and invalid-address oracles still require a separate memory-access contract.
bool pure_cpu_scalar_read(tree value) {
    value = strip(value);
    return value && !has_quantum(value) &&
           (DECL_P(value) || TREE_CODE_CLASS(TREE_CODE(value)) == tcc_reference) &&
           quantum_pure_expression(value);
}

// A deferred CPU calculation needs its selected-domain proof saved with the
// result. Pure scalar captures and literals do not: retaining a new version
// for every reversible controlled update would pin its control and history.
bool deferred_cpu_operand(tree value, unsigned depth = 0) {
    if (!value)
        return false;
    if (depth > 128)
        return true;
    if (!has_quantum(value)) {
        tree leaf = strip(value);
        while (TREE_CODE(leaf) == SAVE_EXPR)
            leaf = strip(TREE_OPERAND(leaf, 0));
        return TREE_CODE(leaf) != INTEGER_CST && !pure_cpu_scalar_read(leaf);
    }
    if (DECL_P(value) || TYPE_P(value))
        return false;
    for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
        if (deferred_cpu_operand(TREE_OPERAND(value, i), depth + 1))
            return true;
    return false;
}

// Recognize the real standard declaration or builtin, including -fno-builtin.
// User definitions with matching names keep their own C semantics.
bool standard_integer_absolute(tree fn) {
    bool recognized =
        fn && !DECL_SAVED_TREE(fn) &&
        (fndecl_built_in_p(fn, BUILT_IN_ABS) || fndecl_built_in_p(fn, BUILT_IN_LABS) ||
         fndecl_built_in_p(fn, BUILT_IN_LLABS) || fndecl_built_in_p(fn, BUILT_IN_IMAXABS));
    if (fn && !recognized && DECL_EXTERNAL(fn) && TREE_PUBLIC(fn) &&
        in_system_header_at(DECL_SOURCE_LOCATION(fn))) {
        std::string name = name_of(fn);
        recognized = name == "abs" || name == "labs" || name == "llabs" || name == "imaxabs";
    }
    return recognized;
}

bool standard_scalar_absolute(tree fn) {
    if (standard_integer_absolute(fn))
        return true;
    bool recognized =
        fn && !DECL_SAVED_TREE(fn) &&
        (fndecl_built_in_p(fn, BUILT_IN_FABS) || fndecl_built_in_p(fn, BUILT_IN_FABSF));
    if (fn && !recognized && DECL_EXTERNAL(fn) && TREE_PUBLIC(fn) &&
        in_system_header_at(DECL_SOURCE_LOCATION(fn))) {
        std::string name = name_of(fn);
        recognized = name == "fabs" || name == "fabsf";
    }
    return recognized;
}

std::string standard_float_math(tree fn, int nargs) {
    if (!fn)
        return "";
    bool is_system = !DECL_SAVED_TREE(fn) && DECL_EXTERNAL(fn) && TREE_PUBLIC(fn) &&
                     in_system_header_at(DECL_SOURCE_LOCATION(fn));
    std::string name = is_system ? name_of(fn) : "";
    if (nargs == 1) {
        if (fndecl_built_in_p(fn, BUILT_IN_SIGNBIT) || fndecl_built_in_p(fn, BUILT_IN_SIGNBITF) ||
            (is_system && (name == "signbit" || name == "__signbit" || name == "__signbitf")))
            return "fsignbit";
        if (fndecl_built_in_p(fn, BUILT_IN_TRUNC) || fndecl_built_in_p(fn, BUILT_IN_TRUNCF) ||
            (is_system && (name == "trunc" || name == "truncf")))
            return "ftrunc";
        if (fndecl_built_in_p(fn, BUILT_IN_FLOOR) || fndecl_built_in_p(fn, BUILT_IN_FLOORF) ||
            (is_system && (name == "floor" || name == "floorf")))
            return "ffloor";
        if (fndecl_built_in_p(fn, BUILT_IN_CEIL) || fndecl_built_in_p(fn, BUILT_IN_CEILF) ||
            (is_system && (name == "ceil" || name == "ceilf")))
            return "fceil";
        if (fndecl_built_in_p(fn, BUILT_IN_ROUND) || fndecl_built_in_p(fn, BUILT_IN_ROUNDF) ||
            (is_system && (name == "round" || name == "roundf")))
            return "fround";
        if (fndecl_built_in_p(fn, BUILT_IN_SQRT) || fndecl_built_in_p(fn, BUILT_IN_SQRTF) ||
            (is_system && (name == "sqrt" || name == "sqrtf")))
            return "fsqrt";
        return "";
    }
    if (nargs == 2) {
        if (fndecl_built_in_p(fn, BUILT_IN_COPYSIGN) || fndecl_built_in_p(fn, BUILT_IN_COPYSIGNF) ||
            (is_system && (name == "copysign" || name == "copysignf")))
            return "fcopysign";
        if (fndecl_built_in_p(fn, BUILT_IN_FMIN) || fndecl_built_in_p(fn, BUILT_IN_FMINF) ||
            (is_system && (name == "fmin" || name == "fminf")))
            return "fmin";
        if (fndecl_built_in_p(fn, BUILT_IN_FMAX) || fndecl_built_in_p(fn, BUILT_IN_FMAXF) ||
            (is_system && (name == "fmax" || name == "fmaxf")))
            return "fmax";
        if (fndecl_built_in_p(fn, BUILT_IN_FDIM) || fndecl_built_in_p(fn, BUILT_IN_FDIMF) ||
            (is_system && (name == "fdim" || name == "fdimf")))
            return "fdim";
    }
    return "";
}

std::string expression(tree value, std::set<unsigned> &deps) {
    if (!value)
        return "{}";
    auto code = TREE_CODE(value);
    if (quantum_heap_accesses.count(value))
        return heap_expression(value, deps);
    if (quantum_heap_byte_reads.count(value))
        return heap_byte_expression(value, deps);
    if (quantum_heap_updates.count(value))
        return heap_effect_expression(value, deps);
    if (quantum_indexed_accesses.count(value))
        return cpu_indexed_expression(value, deps);
    // CPU arithmetic in every controlled consumer must remain lazy.
    bool coherent = coherent_expression_depth || !controls.empty();
    if (coherent && code == CALL_EXPR && call_expr_nargs(value) == 1 &&
        standard_scalar_absolute(get_callee_fndecl(value)))
        return expression(
            build1_loc(at(value), ABS_EXPR, TREE_TYPE(value), CALL_EXPR_ARG(value, 0)), deps);
    std::string ctype = standard_ctype(value);
    if (!ctype.empty() && has_quantum(value))
        return ctype_expression(value, ctype, deps);
    if (code == CALL_EXPR) {
        std::string math_op = standard_float_math(get_callee_fndecl(value), call_expr_nargs(value));
        if (!math_op.empty() && (coherent || has_quantum(value))) {
            int nargs = call_expr_nargs(value);
            if (nargs == 2) {
                auto left_accesses = quantum_accesses(CALL_EXPR_ARG(value, 0), true);
                auto right_accesses = quantum_accesses(CALL_EXPR_ARG(value, 1), true);
                if (conflicting_accesses(left_accesses, right_accesses)) {
                    error_at(
                        at(value),
                        ambiguous_heap_accesses(left_accesses, right_accesses)
                            ? "|c>: unsequenced heap accesses require a proven disjoint-address contract; sequence them explicitly"
                            : "|c>: unsequenced quantum modification and access have no defined C11 result");
                    return "{}";
                }
            }
            if (math_op == "fsignbit") {
                tree arg0 = CALL_EXPR_ARG(value, 0);
                tree atype = TREE_TYPE(arg0);
                if (!atype || !SCALAR_FLOAT_TYPE_P(atype) ||
                    (TYPE_PRECISION(atype) != 32 && TYPE_PRECISION(atype) != 64)) {
                    error_at(
                        at(value),
                        "|c>: quantum floating-point math currently supports 32-bit float and 64-bit double");
                    return "{}";
                }
                std::string sbit = "{\"op\":\"fsignbit\",\"bits\":32,\"signed\":true,\"args\":[" +
                                   expression(arg0, deps) + "]}";
                tree rtype = TREE_TYPE(value);
                if (rtype && INTEGRAL_TYPE_P(rtype) && TYPE_PRECISION(rtype) == 32 &&
                    !TYPE_UNSIGNED(rtype))
                    return sbit;
                return "{\"op\":\"cast\"" + type_json(rtype) + ",\"args\":[" + sbit + "]}";
            }
            tree rtype = TREE_TYPE(value);
            if (!rtype || !SCALAR_FLOAT_TYPE_P(rtype) ||
                (TYPE_PRECISION(rtype) != 32 && TYPE_PRECISION(rtype) != 64)) {
                error_at(
                    at(value),
                    "|c>: quantum floating-point math currently supports 32-bit float and 64-bit double");
                return "{}";
            }
            std::string args_json;
            for (int i = 0; i < nargs; ++i) {
                if (i > 0)
                    args_json += ",";
                tree arg = CALL_EXPR_ARG(value, i);
                tree atype = TREE_TYPE(arg);
                if (atype && SCALAR_FLOAT_TYPE_P(atype) && TYPE_PRECISION(atype) != 32 &&
                    TYPE_PRECISION(atype) != 64) {
                    error_at(
                        at(value),
                        "|c>: quantum floating-point math currently supports 32-bit float and 64-bit double");
                    return "{}";
                }
                std::string aj = expression(arg, deps);
                if (!atype || TYPE_MAIN_VARIANT(atype) != TYPE_MAIN_VARIANT(rtype))
                    aj = "{\"op\":\"cast\"" + type_json(rtype) + ",\"args\":[" + aj + "]}";
                args_json += aj;
            }
            return "{\"op\":" + json(math_op) + type_json(rtype) + ",\"args\":[" + args_json + "]}";
        }
    }
    // GCC inserts scalar UBSan handlers before this pass. In a coherent arm,
    // pure arithmetic belongs to the circuit, whose backend checks definedness.
    // Executing a host handler would eagerly evaluate an inactive branch.
    if (coherent && code == COMPOUND_EXPR && gcc_quantum_sanitizer_guard(TREE_OPERAND(value, 0)) &&
        quantum_pure_expression(TREE_OPERAND(value, 1)))
        return expression(TREE_OPERAND(value, 1), deps);
    if (code != INTEGER_CST && code != REAL_CST && !has_quantum(value) &&
        supported_quantum_scalar(TREE_TYPE(value))) {
        tree inner = value;
        while (CONVERT_EXPR_P(inner) || TREE_CODE(inner) == NON_LVALUE_EXPR)
            inner = TREE_OPERAND(inner, 0);
        tree effect_source = inner;
        while (TREE_CODE(effect_source) == SAVE_EXPR)
            effect_source = TREE_OPERAND(effect_source, 0);
        bool effect = TREE_SIDE_EFFECTS(effect_source) || TREE_THIS_VOLATILE(effect_source);
        // A checked byte capture may contain shared SAVE_EXPR guards. They
        // sequence pure CPU reads; they do not introduce a coherent CPU effect.
        if (cpu_byte_saves.count(inner))
            effect = false;
        // SAVE_EXPR can propagate GCC's side-effect flag through a condition
        // built from checked byte snapshots. Apply the semantic purity test
        // outside coherent arms too; arbitrary CPU calls/effects still fail.
        if (quantum_pure_expression(value))
            effect = false;
        bool captured = cpu_library_saves.count(inner);
        if (effect && (!captured || !controls.empty() || coherent)) {
            error_at(
                at(value),
                "|c>: CPU effects in quantum expressions require once-only capture outside coherent control");
            return "{}";
        }
        tree leaf = inner;
        while (TREE_CODE(leaf) == SAVE_EXPR)
            leaf = TREE_OPERAND(leaf, 0);
        // Pure arithmetic in a coherent arm is lowered lazily on the quantum
        // side. Eager CPU evaluation could otherwise execute inactive UB.
        if (TREE_CODE(inner) != INTEGER_CST && TREE_CODE(inner) != REAL_CST &&
            (!coherent || TREE_CODE(leaf) == VAR_DECL || pure_cpu_scalar_read(leaf) ||
             cpu_byte_saves.count(inner))) {
            unsigned bits = TYPE_PRECISION(TREE_TYPE(value));
            if (bits > 64 || (SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)) && bits != 32 && bits != 64)) {
                error_at(at(value),
                         "|c>: CPU scalar expression bindings currently require at most 64 bits");
                return "{}";
            }
            return cpu_parameter(value);
        }
    }
    if (quantum_value_programs.count(value) && quantum_value_programs.at(value).result) {
        if (expression_frames.empty() || lazy_effect_depth) {
            error_at(at(value), "|c>: quantum value programs require a scheduled ordered consumer");
            return "{}";
        }
        std::set<unsigned> parameters;
        parameters.swap(active_cpu_parameters);
        bool previous_library_prefix = value_program_prefix;
        value_program_prefix = true;
        append(expression_frames.back()->prefix, lower_node(value));
        value_program_prefix = previous_library_prefix;
        active_cpu_parameters.insert(parameters.begin(), parameters.end());
        return expression(quantum_value_programs.at(value).result, deps);
    }
    if (code == COMPOUND_EXPR && discarded_memory_sequence(TREE_OPERAND(value, 0))) {
        if (expression_frames.empty() || lazy_effect_depth) {
            error_at(at(value), "|c>: discarded memory calls require a scheduled ordered consumer");
            return "{}";
        }
        std::set<unsigned> previous_parameters;
        previous_parameters.swap(active_cpu_parameters);
        append(expression_frames.back()->prefix,
               lower_discarded_memory_sequence(TREE_OPERAND(value, 0)));
        active_cpu_parameters.insert(previous_parameters.begin(), previous_parameters.end());
        return expression(TREE_OPERAND(value, 1), deps);
    }
    if (code == SAVE_EXPR) {
        auto cached = expression_saves.find(value);
        if (cached == expression_saves.end()) {
            std::set<unsigned> sources;
            std::set<unsigned> previous;
            previous.swap(active_cpu_parameters);
            std::string result = expression(TREE_OPERAND(value, 0), sources);
            SavedExpression saved{result, sources, active_cpu_parameters};
            active_cpu_parameters.insert(previous.begin(), previous.end());
            cached = expression_saves.emplace(value, saved).first;
        }
        deps.insert(cached->second.sources.begin(), cached->second.sources.end());
        if (!expression_frames.empty())
            expression_frames.back()->reads.insert(cached->second.sources.begin(),
                                                   cached->second.sources.end());
        active_cpu_parameters.insert(cached->second.parameters.begin(),
                                     cached->second.parameters.end());
        return cached->second.text;
    }
    if (code == NON_LVALUE_EXPR)
        return expression(TREE_OPERAND(value, 0), deps);
    if (CONVERT_EXPR_P(value) && TREE_TYPE(value) == void_type_node)
        return expression(TREE_OPERAND(value, 0), deps);
    if (code == C_MAYBE_CONST_EXPR)
        return expression(C_MAYBE_CONST_EXPR_EXPR(value), deps);
    if (code == REAL_CST) {
        unsigned bits = TYPE_PRECISION(TREE_TYPE(value));
        return "{\"op\":\"const\",\"value\":" + std::to_string(encode_float_bits(value, bits)) +
               type_json(TREE_TYPE(value)) + '}';
    }
    if (code == INTEGER_CST) {
        std::string val = TYPE_UNSIGNED(TREE_TYPE(value))
                              ? std::to_string(static_cast<uint64_t>(TREE_INT_CST_LOW(value)))
                              : std::to_string(static_cast<int64_t>(TREE_INT_CST_LOW(value)));
        return "{\"op\":\"const\",\"value\":" + val + type_json(TREE_TYPE(value)) + '}';
    }
    if (quantum(value)) {
        auto &var = variables.at(value);
        consume(var);
        deps.insert(var.id);
        if (!expression_frames.empty())
            expression_frames.back()->reads.insert(var.id);
        if (!var.lowered || var.released || var.moved)
            error_at(at(value), "|c>: use of unavailable, released or moved quantum storage");
        // Range information is valid only until an update/measurement invalidates it.
        return register_expression(var);
    }
    bool increment = code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR ||
                     code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR;
    if ((increment || code == MODIFY_EXPR || code == INIT_EXPR) &&
        quantum(strip(TREE_OPERAND(value, 0)))) {
        if (expression_frames.empty() || lazy_effect_depth) {
            error_at(at(value), "|c>: quantum value effects require a scheduled ordered consumer");
            return "{}";
        }
        tree target = strip(TREE_OPERAND(value, 0));
        bool postfix = code == POSTINCREMENT_EXPR || code == POSTDECREMENT_EXPR;
        // The expression result is an additional read absent from the lvalue
        // occurrence counted in GCC's tree. Postfix freezes that read first.
        ++remaining[variables.at(target).id];
        PendingExpression result("", deps);
        if (postfix)
            result.assign(expression(target, deps), deps);
        std::set<unsigned> parameters;
        parameters.swap(active_cpu_parameters);
        append(expression_frames.back()->prefix, lower_node(value));
        active_cpu_parameters.insert(parameters.begin(), parameters.end());
        if (!postfix)
            result.assign(expression(target, deps), deps);
        return result.finish(deps);
    }
    bool lazy = code == COND_EXPR || code == TRUTH_ANDIF_EXPR || code == TRUTH_ORIF_EXPR ||
                code == TRUTH_AND_EXPR || code == TRUTH_OR_EXPR;
    if (lazy && (INTEGRAL_TYPE_P(TREE_TYPE(value)) || SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)))) {
        unsigned arms = code == COND_EXPR ? 3 : 2;
        for (unsigned i = 1; i < arms; ++i)
            if (!quantum_accesses(TREE_OPERAND(value, i), true).writes.empty())
                return lazy_quantum_expression(value, deps);
    }
    if (code == ABSU_EXPR) {
        // GCC uses this distinct unsigned-result operation when a promoted
        // absolute value is narrowed. Its signed input minimum is representable
        // in the unsigned result (e.g. labs((long)INT_MIN) on this target).
        unsigned width = TYPE_PRECISION(TREE_TYPE(value));
        std::string input = expression(TREE_OPERAND(value, 0), deps);
        input = "{\"op\":\"cast\",\"bits\":" + std::to_string(width) +
                ",\"signed\":true,\"args\":[" + input + "]}";
        return "{\"op\":\"uabs\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + input + "]}";
    }
    if (code == ABS_EXPR) {
        tree operand = TREE_OPERAND(value, 0);
        if (SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)) || SCALAR_FLOAT_TYPE_P(TREE_TYPE(operand))) {
            std::string input = expression(operand, deps);
            if (TYPE_MAIN_VARIANT(TREE_TYPE(value)) != TYPE_MAIN_VARIANT(TREE_TYPE(operand)))
                input =
                    "{\"op\":\"cast\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + input + "]}";
            return "{\"op\":\"fabs\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + input + "]}";
        }
        unsigned width = std::max((unsigned)TYPE_PRECISION(TREE_TYPE(operand)),
                                  (unsigned)TYPE_PRECISION(integer_type_node));
        // GCC can narrow abs before this pass. Restore integer promotion for
        // a small signed source; abs(INT8_MIN) is defined after promotion.
        std::string type = ",\"bits\":" + std::to_string(width) + ",\"signed\":true";
        std::string input = expression(operand, deps);
        input = "{\"op\":\"cast\"" + type + ",\"args\":[" + input + "]}";
        std::string result = "{\"op\":\"abs\"" + type + ",\"args\":[" + input + "]}";
        return "{\"op\":\"cast\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + result + "]}";
    }
    if ((TREE_CODE_CLASS(code) == tcc_binary || TREE_CODE_CLASS(code) == tcc_comparison) &&
        code != TRUTH_ANDIF_EXPR && code != TRUTH_ORIF_EXPR && code != COMPOUND_EXPR) {
        auto left_accesses = quantum_accesses(TREE_OPERAND(value, 0), true);
        auto right_accesses = quantum_accesses(TREE_OPERAND(value, 1), true);
        if (conflicting_accesses(left_accesses, right_accesses)) {
            error_at(
                at(value),
                ambiguous_heap_accesses(left_accesses, right_accesses)
                    ? "|c>: unsequenced heap accesses require a proven disjoint-address contract; sequence them explicitly"
                    : "|c>: unsequenced quantum modification and access have no defined C11 result");
            return "{}";
        }
    }
    const char *op = nullptr;
    int arity = 2;
    if (code == TRUTH_XOR_EXPR) {
        // Logical XOR compares truth values, including non-Boolean operands.
        // Normalize each operand once; reuse existing typed IR operations.
        std::string type = type_json(TREE_TYPE(value));
        std::string left = expression(TREE_OPERAND(value, 0), deps);
        std::string right = expression(TREE_OPERAND(value, 1), deps);
        return "{\"op\":\"ne\"" + type + ",\"args\":[{\"op\":\"not\"" + type + ",\"args\":[" +
               left + "]},{\"op\":\"not\"" + type + ",\"args\":[" + right + "]}]}";
    }
    if (code == MULT_EXPR && !SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)) &&
        TYPE_UNSIGNED(TREE_TYPE(value)) &&
        TYPE_PRECISION(TREE_TYPE(value)) < TYPE_PRECISION(integer_type_node)) {
        unsigned __int128 maximum[2];
        for (unsigned j = 0; j < 2; ++j) {
            tree operand = strip(TREE_OPERAND(value, j));
            tree otype = TREE_TYPE(operand);
            if (quantum(operand))
                maximum[j] = variables.at(operand).range_max;
            else if (TREE_CODE(operand) == INTEGER_CST && tree_fits_uhwi_p(operand))
                maximum[j] = tree_to_uhwi(operand);
            else if (TREE_CODE(operand) == INTEGER_CST && tree_fits_shwi_p(operand)) {
                __int128 v = tree_to_shwi(operand);
                maximum[j] =
                    v < 0 ? static_cast<unsigned __int128>(-v) : static_cast<unsigned __int128>(v);
            } else {
                unsigned prec = TYPE_PRECISION(otype);
                if (prec >= 64)
                    maximum[j] = TYPE_UNSIGNED(otype) ? UINT64_MAX : (uint64_t)INT64_MAX + 1;
                else
                    maximum[j] = TYPE_UNSIGNED(otype)
                                     ? ((static_cast<unsigned __int128>(1) << prec) - 1)
                                     : (static_cast<unsigned __int128>(1) << (prec - 1));
            }
        }
        if (maximum[0] * maximum[1] >
            ((uint64_t{1} << (TYPE_PRECISION(integer_type_node) - 1)) - 1)) {
            error_at(
                at(value),
                "|c>: GCC narrowed a multiplication before the quantum pass; compute a full unsigned result before narrowing to preserve the arithmetic contract");
            return "{}";
        }
    }
    if (code == UNORDERED_EXPR || code == ORDERED_EXPR || code == UNLT_EXPR || code == UNLE_EXPR ||
        code == UNGT_EXPR || code == UNGE_EXPR || code == UNEQ_EXPR || code == LTGT_EXPR) {
        tree a = TREE_OPERAND(value, 0);
        tree b = TREE_OPERAND(value, 1);
        tree atype = TREE_TYPE(a), btype = TREE_TYPE(b);
        if (!atype || !btype || !SCALAR_FLOAT_TYPE_P(atype) || !SCALAR_FLOAT_TYPE_P(btype) ||
            (TYPE_PRECISION(atype) != 32 && TYPE_PRECISION(atype) != 64) ||
            (TYPE_PRECISION(btype) != 32 && TYPE_PRECISION(btype) != 64)) {
            error_at(
                at(value),
                "|c>: quantum floating-point comparisons currently support 32-bit float and 64-bit double");
            return "{}";
        }
        bool same =
            operand_equal_p(a, b, 0) && TYPE_MAIN_VARIANT(atype) == TYPE_MAIN_VARIANT(btype);
        std::string left = expression(a, deps);
        std::string right = same ? left : expression(b, deps);
        if (TYPE_MAIN_VARIANT(atype) != TYPE_MAIN_VARIANT(btype)) {
            tree common = TYPE_PRECISION(atype) >= TYPE_PRECISION(btype) ? atype : btype;
            if (TYPE_MAIN_VARIANT(atype) != TYPE_MAIN_VARIANT(common))
                left = "{\"op\":\"cast\"" + type_json(common) + ",\"args\":[" + left + "]}";
            if (TYPE_MAIN_VARIANT(btype) != TYPE_MAIN_VARIANT(common))
                right = "{\"op\":\"cast\"" + type_json(common) + ",\"args\":[" + right + "]}";
        }
        auto bin =
            [](const char *bop, const std::string &t, const std::string &x, const std::string &y) {
                return std::string("{\"op\":\"") + bop + "\"" + t + ",\"args\":[" + x + "," + y +
                       "]}";
            };
        auto unnot = [](const std::string &t, const std::string &x) {
            return "{\"op\":\"not\"" + t + ",\"args\":[" + x + "]}";
        };
        std::string rt = type_json(TREE_TYPE(value));
        std::string b1 = ",\"bits\":1,\"signed\":false";
        switch (code) {
        case UNORDERED_EXPR:
            return same ? bin("fne", rt, left, left)
                        : unnot(rt,
                                bin("lor",
                                    b1,
                                    bin("fle", b1, left, right),
                                    bin("fgt", b1, left, right)));
        case ORDERED_EXPR:
            return same ? bin("feq", rt, left, left)
                        : bin("lor", rt, bin("fle", b1, left, right), bin("fgt", b1, left, right));
        case UNLT_EXPR:
            return unnot(rt, bin("fge", b1, left, right));
        case UNLE_EXPR:
            return unnot(rt, bin("fgt", b1, left, right));
        case UNGT_EXPR:
            return unnot(rt, bin("fle", b1, left, right));
        case UNGE_EXPR:
            return unnot(rt, bin("flt", b1, left, right));
        case UNEQ_EXPR:
            return unnot(rt,
                         bin("lor", b1, bin("flt", b1, left, right), bin("fgt", b1, left, right)));
        case LTGT_EXPR:
            return bin("lor", rt, bin("flt", b1, left, right), bin("fgt", b1, left, right));
        default:
            break;
        }
    }
    bool float_result = TREE_TYPE(value) && SCALAR_FLOAT_TYPE_P(TREE_TYPE(value));
    bool float_args = EXPR_P(value) && TREE_OPERAND_LENGTH(value) > 0 && TREE_OPERAND(value, 0) &&
                      TREE_TYPE(TREE_OPERAND(value, 0)) &&
                      SCALAR_FLOAT_TYPE_P(TREE_TYPE(TREE_OPERAND(value, 0)));
    switch (code) {
    case NOP_EXPR:
    case CONVERT_EXPR:
    case VIEW_CONVERT_EXPR:
    case FLOAT_EXPR:
    case FIX_TRUNC_EXPR:
        op = "cast";
        arity = 1;
        break;
    case PLUS_EXPR:
        op = float_result ? "fadd" : "add";
        break;
    case MINUS_EXPR:
        op = float_result ? "fsub" : "sub";
        break;
    case MULT_EXPR:
        op = float_result ? "fmul" : "mul";
        break;
    case RDIV_EXPR:
        if (!float_result) {
            error_at(at(value), "|c>: division requires floating-point or integer division");
            return "{}";
        }
        op = "fdiv";
        break;
    case TRUNC_DIV_EXPR:
        op = "div";
        break;
    case TRUNC_MOD_EXPR:
        op = "mod";
        break;
    case BIT_AND_EXPR:
        op = "band";
        break;
    case BIT_IOR_EXPR:
        op = "bor";
        break;
    case BIT_XOR_EXPR:
        op = "bxor";
        break;
    case LSHIFT_EXPR:
        op = "shl";
        break;
    case RSHIFT_EXPR:
        op = "shr";
        break;
    case EQ_EXPR:
        op = float_args ? "feq" : "eq";
        break;
    case NE_EXPR:
        op = float_args ? "fne" : "ne";
        break;
    case LT_EXPR:
        op = float_args ? "flt" : "lt";
        break;
    case LE_EXPR:
        op = float_args ? "fle" : "le";
        break;
    case GT_EXPR:
        op = float_args ? "fgt" : "gt";
        break;
    case GE_EXPR:
        op = float_args ? "fge" : "ge";
        break;
    case TRUTH_ANDIF_EXPR:
    case TRUTH_AND_EXPR:
        op = "land";
        break;
    case TRUTH_ORIF_EXPR:
    case TRUTH_OR_EXPR:
        op = "lor";
        break;
    case TRUTH_NOT_EXPR:
        op = "not";
        arity = 1;
        break;
    case COND_EXPR:
        op = "select";
        arity = 3;
        break;
    case COMPOUND_EXPR:
        op = "sequence";
        break;
    case BIT_NOT_EXPR:
        op = "bnot";
        arity = 1;
        break;
    case NEGATE_EXPR:
        op = float_result ? "fneg" : "neg";
        arity = 1;
        break;
    default:
        error_at(at(value),
                 "|c>: unsupported GCC quantum expression node %qs",
                 get_tree_code_name(code));
        return "{}";
    }
    PendingExpression result("{\"op\":" + json(op) + type_json(TREE_TYPE(value)) + ",\"args\":[",
                             deps);
    for (int i = 0; i < arity; ++i) {
        if (i)
            result.saved.text += ',';
        bool lazy_arm =
            i && (code == COND_EXPR || code == TRUTH_ANDIF_EXPR || code == TRUTH_ORIF_EXPR ||
                  code == TRUTH_AND_EXPR || code == TRUTH_OR_EXPR);
        bool coherent_arm = lazy_arm && has_quantum(TREE_OPERAND(value, 0));
        // Effectful scalar arms have already used a saved decision above.
        // Pure arms still keep their arithmetic within the selected branch.
        coherent_expression_depth += coherent_arm;
        lazy_effect_depth += lazy_arm;
        std::string operand = expression(TREE_OPERAND(value, i), deps);
        result.assign(result.saved.text + operand, deps);
        lazy_effect_depth -= lazy_arm;
        coherent_expression_depth -= coherent_arm;
    }
    result.saved.text += "]}";
    return result.finish(deps);
}

std::string evaluate_expression(tree value, std::set<unsigned> &deps, tree *prefix) {
    ExpressionFrame frame{prefix, {}};
    expression_frames.push_back(&frame);
    std::string result = expression(value, deps);
    expression_frames.pop_back();
    return result;
}

#include "quantum_phase.inc"

std::string inverse_operation(unsigned id, const std::string &expression) {
    return "{\"op\":\"quncompute\",\"id\":" + std::to_string(id) +
           (expression.empty() || expression.find("\"op\":\"parameter\"") != std::string::npos
                ? ",\"saved\":true}"
                : ",\"expr\":" + expression + '}');
}

std::string cast_result(std::string expr, Variable &var) {
    return "{\"op\":\"cast\",\"bits\":" + std::to_string(var.width) +
           ",\"signed\":" + (var.is_signed ? "true" : "false") +
           (var.is_float ? ",\"float\":true" : "") + ",\"args\":[" + expr + "]}";
}

bool dependent(unsigned id) {
    for (const auto *frame : expression_frames)
        if (frame->reads.count(id))
            return true;
    for (auto &entry : variables) {
        auto &var = entry.second;
        if (var.lowered && var.derived && !var.released &&
            (!var.measured || var.pending_destruction) && !var.moved && var.dependencies.count(id))
            return true;
    }
    return false;
}

void cleanup(tree *list);

void materialize_observed_dependents(unsigned target_id, location_t loc, tree *list) {
    std::set<unsigned> closure;
    std::vector<unsigned> frontier{target_id};
    while (!frontier.empty()) {
        unsigned src = frontier.back();
        frontier.pop_back();
        for (const auto &entry : variables) {
            const auto &v = entry.second;
            if (v.lowered && v.derived && !v.released && (!v.measured || v.pending_destruction) &&
                !v.moved && v.dependencies.count(src) && closure.insert(v.id).second)
                frontier.push_back(v.id);
        }
    }
    if (closure.empty())
        return;
    std::vector<Variable *> targets;
    for (auto &entry : variables) {
        auto &v = entry.second;
        if (!v.lowered || !v.derived || v.released || v.moved || !closure.count(v.id))
            continue;
        if (v.history ||
            ((v.private_capture || auto_clean_zeros.count(v.decl)) && !remaining[v.id]))
            continue;
        if (!directly_observed_quantum_outputs.count(v.decl))
            return;
        targets.push_back(&v);
    }
    if (targets.empty())
        return;
    std::sort(targets.begin(), targets.end(), [](const Variable *a, const Variable *b) {
        return a->id < b->id;
    });
    for (Variable *other : targets) {
        append(
            list,
            emit_operation("{\"op\":\"qmaterialize\",\"id\":" + std::to_string(other->id) +
                               ",\"optional\":" + (other->optional_definition ? "true" : "false") +
                               control_json() + '}',
                           loc));
        taint_uniform(other->id);
        other->derived = false;
        other->optional_definition = false;
        other->dependencies.clear();
        other->creation.clear();
    }
    cleanup(list);
}

void cleanup(tree *list) {
    if (dynamic_depth || !controls.empty())
        return;
    std::vector<Variable *> ordered;
    ordered.reserve(variables.size());
    for (auto &entry : variables)
        ordered.push_back(&entry.second);
    std::sort(ordered.begin(), ordered.end(), [](const Variable *a, const Variable *b) {
        if (a->optional_definition != b->optional_definition)
            return a->optional_definition > b->optional_definition;
        return a->id > b->id;
    });
    bool changed;
    do {
        changed = false;
        for (Variable *var_ptr : ordered) {
            auto &var = *var_ptr;
            bool borrowed = false;
            for (const auto *frame : expression_frames)
                borrowed |= frame->reads.count(var.id) != 0;
            if (borrowed)
                continue;
            if (var.lowered && var.optional_definition && !var.released && !var.moved &&
                !var.measured && !var.pending_destruction && !remaining[var.id]) {
                append(list,
                       emit_operation("{\"op\":\"qdispose\",\"id\":" + std::to_string(var.id) + '}',
                                      at(var.decl)));
                var.released = true;
                changed = true;
                continue;
            }
            if (var.lowered && var.history && !var.derived && !var.released && !var.moved &&
                !remaining[var.id] && !dependent(var.id)) {
                append(list,
                       emit_operation("{\"op\":\"qhistory_end\",\"id\":" + std::to_string(var.id) +
                                          '}',
                                      at(var.decl)));
                var.released = true;
                changed = true;
                continue;
            }
            if (var.lowered && var.measured && var.clean && !var.released && !var.moved &&
                !remaining[var.id] && !dependent(var.id)) {
                append(list,
                       emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(var.id) + '}',
                                      at(var.decl)));
                var.released = true;
                changed = true;
                continue;
            }
            if (var.lowered && auto_clean_zeros.count(var.decl) && !var.derived && !var.history &&
                (var.clean || (var.basis_known && var.lower == var.upper)) && !var.released &&
                !var.moved && !var.measured && !remaining[var.id] && !dependent(var.id)) {
                if (!var.clean)
                    append(
                        list,
                        emit_operation("{\"op\":\"qreset\",\"id\":" + std::to_string(var.id) + '}',
                                       at(var.decl)));
                append(list,
                       emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(var.id) + '}',
                                      at(var.decl)));
                var.released = true;
                changed = true;
                continue;
            }
            if (!var.lowered || (!var.derived && !auto_clean_zeros.count(var.decl)) ||
                var.released || var.measured || var.moved || remaining[var.id] || dependent(var.id))
                continue;
            if (var.optional_definition || !var.derived)
                append(list,
                       emit_operation("{\"op\":\"qdispose\",\"id\":" + std::to_string(var.id) + '}',
                                      at(var.decl)));
            else {
                append(list, emit_operation(inverse_operation(var.id, var.creation), at(var.decl)));
                append(list,
                       emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(var.id) + '}',
                                      at(var.decl)));
            }
            var.released = true;
            changed = true;
        }
    } while (changed);
}

int affine_parity(tree value, unsigned width, tree &source, unsigned depth = 0) {
    if (!value || depth > 128)
        return -1;
    if (CONVERT_EXPR_P(value) || TREE_CODE(value) == NON_LVALUE_EXPR) {
        if (INTEGRAL_TYPE_P(TREE_TYPE(value)) && TYPE_PRECISION(TREE_TYPE(value)) < width)
            return -1;
        return affine_parity(TREE_OPERAND(value, 0), width, source, depth + 1);
    }
    if (TREE_CODE(value) == INTEGER_CST)
        return 0;
    if (quantum(value)) {
        if (source && source != value)
            return -1;
        source = value;
        return 1;
    }
    auto code = TREE_CODE(value);
    if (code == NEGATE_EXPR || code == BIT_NOT_EXPR)
        return affine_parity(TREE_OPERAND(value, 0), width, source, depth + 1);
    if (code == PLUS_EXPR || code == MINUS_EXPR) {
        int a = affine_parity(TREE_OPERAND(value, 0), width, source, depth + 1);
        int b = affine_parity(TREE_OPERAND(value, 1), width, source, depth + 1);
        return a < 0 || b < 0 ? -1 : a ^ b;
    }
    if (code == MULT_EXPR) {
        tree a = strip(TREE_OPERAND(value, 0)), b = strip(TREE_OPERAND(value, 1));
        tree literal = TREE_CODE(a) == INTEGER_CST ? a : b;
        if (TREE_CODE(literal) != INTEGER_CST)
            return -1;
        int coefficient =
            affine_parity(literal == a ? TREE_OPERAND(value, 1) : TREE_OPERAND(value, 0),
                          width,
                          source,
                          depth + 1);
        return coefficient < 0 ? -1 : coefficient & (TREE_INT_CST_LOW(literal) & 1);
    }
    return -1;
}

bool lossy_assignment(tree value, unsigned width, unsigned depth = 0) {
    if (depth > 128)
        return true;
    if (value && TREE_TYPE(value) && SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)))
        return true;
    while (CONVERT_EXPR_P(value) || TREE_CODE(value) == NON_LVALUE_EXPR) {
        if (TREE_TYPE(value) && SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)))
            return true;
        if (INTEGRAL_TYPE_P(TREE_TYPE(value)) && TYPE_PRECISION(TREE_TYPE(value)) < width)
            return true;
        value = TREE_OPERAND(value, 0);
    }
    if (value && TREE_TYPE(value) && SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)))
        return true;
    auto code = TREE_CODE(value);
    tree affine_source = NULL_TREE;
    int parity = width > 1 ? affine_parity(value, width, affine_source) : -1;
    if (parity >= 0)
        return parity == 0;
    if (width == 1 && dynamic_depth == cpu_branches.size()) {
        if (code == TRUTH_NOT_EXPR ||
            (code == BIT_NOT_EXPR && TYPE_PRECISION(TREE_TYPE(value)) == 1) || quantum(value))
            return false;
        if (code == EQ_EXPR || code == NE_EXPR) {
            tree a = strip(TREE_OPERAND(value, 0)), b = strip(TREE_OPERAND(value, 1));
            tree literal = TREE_CODE(a) == INTEGER_CST ? a : b;
            tree source = literal == a ? b : a;
            bool boolean_view = quantum(source) || (TREE_CODE(source) == BIT_NOT_EXPR &&
                                                    TYPE_PRECISION(TREE_TYPE(source)) == 1 &&
                                                    quantum(strip(TREE_OPERAND(source, 0))));
            if (boolean_view && TYPE_PRECISION(TREE_TYPE(source)) == 1 &&
                TREE_CODE(literal) == INTEGER_CST && tree_fits_uhwi_p(literal) &&
                tree_to_uhwi(literal) <= 1)
                return false;
        }
        return true;
    }
    if (width == 1 && (code == PLUS_EXPR || code == MINUS_EXPR))
        return true;
    if (code == TRUNC_DIV_EXPR || code == LSHIFT_EXPR || code == RSHIFT_EXPR) {
        tree amount = strip(TREE_OPERAND(value, 1));
        if (TREE_CODE(amount) == INTEGER_CST &&
            (code == TRUNC_DIV_EXPR ? integer_onep(amount) : integer_zerop(amount)))
            return false;
        return true;
    }
    if (code == TRUNC_MOD_EXPR)
        return true;
    if (code == BIT_AND_EXPR || code == BIT_IOR_EXPR) {
        tree a = strip(TREE_OPERAND(value, 0)), b = strip(TREE_OPERAND(value, 1));
        tree literal = TREE_CODE(a) == INTEGER_CST ? a : b;
        uint64_t mask = width == 64 ? UINT64_MAX : ((uint64_t{1} << width) - 1);
        if (TREE_CODE(literal) == INTEGER_CST &&
            (code == BIT_AND_EXPR
                 ? (static_cast<uint64_t>(TREE_INT_CST_LOW(literal)) & mask) == mask
                 : integer_zerop(literal)))
            return false;
        return !has_quantum(TREE_OPERAND(value, 0)) || !has_quantum(TREE_OPERAND(value, 1));
    }
    if (code == MULT_EXPR) {
        tree a = strip(TREE_OPERAND(value, 0)), b = strip(TREE_OPERAND(value, 1));
        tree coefficient = TREE_CODE(a) == INTEGER_CST ? a : b;
        return TREE_CODE(coefficient) != INTEGER_CST ||
               (width == 1 ? integer_zerop(coefficient) : !(TREE_INT_CST_LOW(coefficient) & 1));
    }
    if (code == PLUS_EXPR || code == MINUS_EXPR || code == NEGATE_EXPR || code == BIT_NOT_EXPR ||
        code == BIT_XOR_EXPR)
        for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
            if (has_quantum(TREE_OPERAND(value, i)) &&
                lossy_assignment(TREE_OPERAND(value, i), width, depth + 1))
                return true;
    return false;
}

bool references_storage(tree value, tree storage) {
    auto inspect = [](tree *node, int *walk, void *data) -> tree {
        if (*node == static_cast<tree>(data))
            return *node;
        if (DECL_P(*node) || TYPE_P(*node))
            *walk = 0;
        return NULL_TREE;
    };
    return value && walk_tree(&value, inspect, storage, nullptr);
}

tree usual_integer_type(tree left, tree right) {
    tree a = TYPE_MAIN_VARIANT(TREE_TYPE(left)), b = TYPE_MAIN_VARIANT(TREE_TYPE(right));
    if (TYPE_PRECISION(a) < TYPE_PRECISION(integer_type_node))
        a = integer_type_node;
    if (TYPE_PRECISION(b) < TYPE_PRECISION(integer_type_node))
        b = integer_type_node;
    if (TYPE_UNSIGNED(a) == TYPE_UNSIGNED(b))
        return TYPE_PRECISION(a) >= TYPE_PRECISION(b) ? a : b;
    tree u = TYPE_UNSIGNED(a) ? a : b, s = TYPE_UNSIGNED(a) ? b : a;
    return TYPE_PRECISION(u) >= TYPE_PRECISION(s) ? u : s;
}

bool narrowed_integer_arithmetic(tree value) {
    if (TYPE_PRECISION(TREE_TYPE(value)) < TYPE_PRECISION(integer_type_node))
        return true; // C binary arithmetic cannot have an unpromoted byte type.
    for (unsigned side = 0; side < 2; ++side) {
        tree operand = TREE_OPERAND(value, side);
        if (CONVERT_EXPR_P(operand) && CONVERT_EXPR_P(TREE_OPERAND(operand, 0)) &&
            TYPE_PRECISION(TREE_TYPE(operand)) == TYPE_PRECISION(TREE_TYPE(value)) &&
            TYPE_PRECISION(TREE_TYPE(TREE_OPERAND(operand, 0))) > TYPE_PRECISION(TREE_TYPE(value)))
            return true;
    }
    return false;
}

tree before_integer_narrowing(tree operand, tree type) {
    return CONVERT_EXPR_P(operand) &&
                   TYPE_MAIN_VARIANT(TREE_TYPE(operand)) == TYPE_MAIN_VARIANT(type)
               ? TREE_OPERAND(operand, 0)
               : operand;
}

// GCC distributes an assignment's narrowing over +, - and *. Its extra
// operand conversion encloses the original promotion or explicit C cast.
// Restore the promoted operation without folding away that domain again.
tree restore_integer_arithmetic(tree value, std::map<tree, tree> &memo, unsigned depth = 0) {
    if (!value || DECL_P(value) || TYPE_P(value) || CONSTANT_CLASS_P(value) ||
        cpu_byte_saves.count(value) || cpu_library_saves.count(value) ||
        expression_saves.count(value) || quantum_heap_accesses.count(value) ||
        quantum_heap_byte_reads.count(value) || quantum_heap_updates.count(value) ||
        quantum_indexed_accesses.count(value) || quantum_coherent_accesses.count(value) ||
        quantum_value_programs.count(value))
        return value;
    auto found = memo.find(value);
    if (found != memo.end())
        return found->second;
    if (depth > 128) {
        error_at(at(value), "|c>: promoted arithmetic exceeds its checked tree depth");
        return value;
    }
    auto code = TREE_CODE(value);
    tree result = copy_node(value);
    if ((code == PLUS_EXPR || code == MINUS_EXPR || code == MULT_EXPR) &&
        INTEGRAL_TYPE_P(TREE_TYPE(value))) {
        bool narrowed = narrowed_integer_arithmetic(value);
        tree a = TREE_OPERAND(value, 0), b = TREE_OPERAND(value, 1);
        if (narrowed) {
            a = before_integer_narrowing(a, TREE_TYPE(value));
            b = before_integer_narrowing(b, TREE_TYPE(value));
        }
        a = restore_integer_arithmetic(a, memo, depth + 1);
        b = restore_integer_arithmetic(b, memo, depth + 1);
        tree type = usual_integer_type(a, b);
        auto promote_operand = [&](tree op) {
            return TREE_TYPE(op) == type ? op : build1_loc(at(value), NOP_EXPR, type, op);
        };
        result = build2_loc(at(value), code, type, promote_operand(a), promote_operand(b));
    } else if (EXPR_P(value)) {
        for (int i = 0; i < TREE_OPERAND_LENGTH(value); ++i)
            TREE_OPERAND(result, i) =
                restore_integer_arithmetic(TREE_OPERAND(value, i), memo, depth + 1);
        if (code == SAVE_EXPR)
            TREE_TYPE(result) = TREE_TYPE(TREE_OPERAND(result, 0));
    }
    memo.emplace(value, result);
    return result;
}

std::string select_controls(std::string value,
                            const std::string &inactive,
                            unsigned width,
                            bool is_signed,
                            std::set<unsigned> &deps,
                            bool is_float = false) {
    for (auto control = controls.rbegin(); control != controls.rend(); ++control) {
        deps.insert(control->first);
        std::string flag = "{\"op\":\"reg\",\"id\":" + std::to_string(control->first) +
                           ",\"bits\":1,\"signed\":false}";
        value = "{\"op\":\"select\",\"bits\":" + std::to_string(width) +
                ",\"signed\":" + (is_signed ? "true" : "false") +
                (is_float ? ",\"float\":true" : "") + ",\"args\":[" + flag + ',' +
                (control->second ? value : inactive) + ',' + (control->second ? inactive : value) +
                "]}";
    }
    return value;
}

// Snapshot a lazy decision before its selected effects. The result uses that
// same decision even when an arm overwrites the source condition. All storage
// has an unconditional lifetime; only value transformations are controlled.
std::string lazy_quantum_expression(tree value, std::set<unsigned> &deps) {
    if (expression_frames.empty()) {
        error_at(at(value), "|c>: lazy quantum value effects require an ordered consumer");
        return "{}";
    }
    auto code = TREE_CODE(value);
    tree *prefix = expression_frames.back()->prefix;
    std::set<unsigned> previous_parameters, condition_sources;
    previous_parameters.swap(active_cpu_parameters);
    std::string predicate = "{\"op\":\"cast\",\"bits\":1,\"signed\":false,\"args\":[" +
                            expression(TREE_OPERAND(value, 0), condition_sources) + "]}";
    predicate = select_controls(predicate,
                                "{\"op\":\"const\",\"bits\":1,\"signed\":false,\"value\":0}",
                                1,
                                false,
                                condition_sources);
    unsigned flag = next_id++;
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    append(prefix,
           emit_cpu_storage("{\"op\":\"qalloc\",\"id\":" + std::to_string(flag) +
                                ",\"width\":1,\"signed\":false,\"ancilla\":true}",
                            at(value),
                            flag,
                            true));
    active_cpu_parameters.swap(parameters);
    append(prefix,
           emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(flag) +
                              ",\"expr\":" + predicate + '}',
                          at(value)));
    Variable guard{};
    guard.id = flag;
    guard.width = 1;
    guard.range_max = 1;
    guard.lowered = guard.derived = guard.history = true;
    guard.optional_definition = !cpu_branches.empty();
    guard.dependencies = condition_sources;
    guard.creation = predicate;
    guard.decl =
        build_decl(at(value), VAR_DECL, get_identifier("__cket_lazy_guard"), boolean_type_node);
    variables.emplace(guard.decl, guard);
    deps.insert(flag);
    expression_frames.back()->reads.insert(flag);
    unsigned previous_lazy_depth = lazy_effect_depth;
    lazy_effect_depth = 0;
    ++coherent_expression_depth;
    PendingExpression yes("", deps), no("", deps);
    if (code == COND_EXPR) {
        controls.push_back({flag, 1});
        yes.assign(expression(TREE_OPERAND(value, 1), deps), deps);
        controls.back().second = 0;
        no.assign(expression(TREE_OPERAND(value, 2), deps), deps);
        controls.pop_back();
    } else {
        bool conjunction = code == TRUTH_ANDIF_EXPR || code == TRUTH_AND_EXPR;
        controls.push_back({flag, conjunction ? 1u : 0u});
        std::string right = "{\"op\":\"cast\",\"bits\":1,\"signed\":false,\"args\":[" +
                            expression(TREE_OPERAND(value, 1), deps) + "]}";
        controls.pop_back();
        yes.assign(conjunction ? right
                               : "{\"op\":\"const\",\"bits\":1,\"signed\":false,\"value\":1}",
                   deps);
        no.assign(conjunction ? "{\"op\":\"const\",\"bits\":1,\"signed\":false,\"value\":0}"
                              : right,
                  deps);
    }
    --coherent_expression_depth;
    lazy_effect_depth = previous_lazy_depth;
    active_cpu_parameters.insert(previous_parameters.begin(), previous_parameters.end());
    append(prefix,
           emit_cpu_storage(
               "{\"op\":\"qretain\",\"id\":" + std::to_string(flag) + '}', at(value), flag, false));
    std::string decision =
        "{\"op\":\"reg\",\"id\":" + std::to_string(flag) + ",\"bits\":1,\"signed\":false}";
    std::string yes_value =
        "{\"op\":\"cast\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + yes.finish(deps) + "]}";
    std::string no_value =
        "{\"op\":\"cast\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + no.finish(deps) + "]}";
    return "{\"op\":\"select\"" + type_json(TREE_TYPE(value)) + ",\"args\":[" + decision + ',' +
           yes_value + ',' + no_value + "]}";
}

// Decision ancestors cannot borrow their own conditional old-value view:
// that would create a cycle. Preserve those decisions as roots. Other saved
// consumers are transported across the exchange by qswap's checked rebind.
void materialize_assignment_borrows(unsigned target, location_t loc, tree *list) {
    std::set<unsigned> decision_inputs;
    std::set<unsigned> deferred_inputs;
    std::vector<unsigned> pending;
    for (const auto &control : controls)
        pending.push_back(control.first);
    while (!pending.empty()) {
        unsigned id = pending.back();
        pending.pop_back();
        if (!decision_inputs.insert(id).second)
            continue;
        for (const auto &entry : variables)
            if (entry.second.id == id && entry.second.lowered && !entry.second.moved &&
                !entry.second.released)
                pending.insert(pending.end(),
                               entry.second.dependencies.begin(),
                               entry.second.dependencies.end());
    }
    for (auto &entry : variables) {
        auto &value = entry.second;
        bool possible_inverse =
            value.derived ||
            (value.optional_definition && (value.id == target || decision_inputs.count(value.id)));
        if (!value.lowered || !possible_inverse || value.released || value.moved ||
            value.measured ||
            (value.id != target && !value.dependencies.count(target) && !value.creation.empty()))
            continue;
        if (value.id != target && !decision_inputs.count(value.id) && !value.creation.empty())
            continue;
        append(
            list,
            emit_operation("{\"op\":\"qmaterialize\",\"id\":" + std::to_string(value.id) +
                               ",\"optional\":" + (value.optional_definition ? "true" : "false") +
                               control_json() + '}',
                           loc));
        taint_uniform(value.id);
        deferred_inputs.insert(value.dependencies.begin(), value.dependencies.end());
        value.derived = false;
        value.optional_definition = value.runtime_history = true;
        value.dependencies.clear();
        value.creation.clear();
    }
    // A proved inactive materialization preserves the runtime inverse even
    // though the compiler must allow the possible active path. Its ancestors
    // still need their real consumer lifetimes, rather than qhistory_end now.
    pending.assign(deferred_inputs.begin(), deferred_inputs.end());
    std::set<unsigned> visited;
    while (!pending.empty()) {
        unsigned id = pending.back();
        pending.pop_back();
        if (!visited.insert(id).second)
            continue;
        for (auto &entry : variables) {
            auto &input = entry.second;
            if (input.id != id || !input.lowered || input.released || input.moved)
                continue;
            input.optional_definition = input.runtime_history = true;
            pending.insert(pending.end(), input.dependencies.begin(), input.dependencies.end());
        }
    }
}

// SAVE_EXPR caches are compiler-owned normalized JSON. After a controlled
// wire exchange, their old value is in history on the active path and still
// in public storage on the inactive path. Preserve that logical old view.
void rebind_guarded_saves(const Variable &var,
                          unsigned history,
                          const std::string &bit_mask = "",
                          const std::set<unsigned> &mask_parameters = {},
                          const std::set<unsigned> &mask_sources = {}) {
    std::string fl = var.is_float ? ",\"float\":true" : "";
    std::string leaf = "{\"op\":\"reg\",\"id\":" + std::to_string(var.id) +
                       ",\"bits\":" + std::to_string(var.width) +
                       ",\"signed\":" + (var.is_signed ? "true" : "false") + fl + '}';
    std::string previous = "{\"op\":\"reg\",\"id\":" + std::to_string(history) +
                           ",\"bits\":" + std::to_string(var.width) +
                           ",\"signed\":" + (var.is_signed ? "true" : "false") + fl + '}';
    std::set<unsigned> sources{var.id, history};
    sources.insert(mask_sources.begin(), mask_sources.end());
    previous = select_controls(previous, leaf, var.width, var.is_signed, sources, var.is_float);
    if (!bit_mask.empty()) {
        std::string type = ",\"bits\":" + std::to_string(var.width) + ",\"signed\":false";
        auto cast = [&](const std::string &value) {
            return "{\"op\":\"cast\"" + type + ",\"args\":[" + value + "]}";
        };
        std::string mask = cast(bit_mask);
        std::string kept = "{\"op\":\"band\"" + type + ",\"args\":[" + cast(leaf) +
                           ",{\"op\":\"bnot\"" + type + ",\"args\":[" + mask + "]}]}";
        std::string changed =
            "{\"op\":\"band\"" + type + ",\"args\":[" + cast(previous) + ',' + mask + "]}";
        previous = "{\"op\":\"cast\",\"bits\":" + std::to_string(var.width) +
                   ",\"signed\":" + (var.is_signed ? "true" : "false") +
                   ",\"args\":[{\"op\":\"bor\"" + type + ",\"args\":[" + kept + ',' + changed +
                   "]}]}";
    }
    // The engine can inline stable private decisions into its inverse. Keep
    // their original input versions visible to later compiler lifetime checks.
    std::vector<unsigned> pending(sources.begin(), sources.end());
    std::set<unsigned> visited;
    while (!pending.empty()) {
        unsigned id = pending.back();
        pending.pop_back();
        if (!visited.insert(id).second)
            continue;
        for (const auto &entry : variables)
            if (entry.second.id == id && entry.second.lowered && !entry.second.moved &&
                !entry.second.released)
                for (unsigned source : entry.second.dependencies)
                    if (sources.insert(source).second)
                        pending.push_back(source);
    }
    std::string marker = "{\"op\":\"reg\",\"id\":" + std::to_string(var.id) + ',';
    auto transport = [&](std::string &text) {
        size_t begin = 0;
        bool changed = false;
        while ((begin = text.find(marker, begin)) != std::string::npos) {
            size_t end = text.find('}', begin);
            if (end == std::string::npos)
                gcc_unreachable();
            text.replace(begin, end - begin + 1, previous);
            begin += previous.size();
            changed = true;
        }
        return changed;
    };
    for (auto &entry : expression_saves) {
        auto &saved = entry.second;
        if (!saved.sources.count(var.id))
            continue;
        if (transport(saved.text))
            saved.parameters.insert(mask_parameters.begin(), mask_parameters.end());
        saved.sources.insert(sources.begin(), sources.end());
    }
    for (auto *saved : pending_expression_saves) {
        if (!saved->sources.count(var.id))
            continue;
        if (transport(saved->text))
            saved->parameters.insert(mask_parameters.begin(), mask_parameters.end());
        saved->sources.insert(sources.begin(), sources.end());
    }
    for (auto &entry : variables) {
        auto &saved = entry.second;
        if (!saved.lowered || !saved.derived || saved.released || saved.moved ||
            saved.id == var.id || !saved.dependencies.count(var.id))
            continue;
        transport(saved.creation);
        saved.dependencies.insert(sources.begin(), sources.end());
        saved.dependencies.erase(saved.id);
        saved.optional_definition = saved.runtime_history = true;
    }
    // Actual saved inverses may outlive a compiler-visible borrower while
    // disposal waits for another consumer. Let runtime disposal order them.
    for (const auto &control : controls)
        for (auto &entry : variables)
            if (entry.second.id == control.first && entry.second.derived)
                entry.second.optional_definition = entry.second.runtime_history = true;
    for (auto *frame : expression_frames)
        if (frame->reads.count(var.id))
            frame->reads.insert(sources.begin(), sources.end());
}

void patched_assignment(Variable &var,
                        const std::string &expr,
                        const std::set<unsigned> &deps,
                        tree bit_mask,
                        location_t loc,
                        tree *list,
                        tree quantum_mask = NULL_TREE) {
    std::set<unsigned> mask_parameters;
    std::string mask;
    tree literal = strip(fold(bit_mask));
    if (TREE_CODE(literal) == INTEGER_CST && tree_fits_uhwi_p(literal))
        mask = "{\"op\":\"const\",\"bits\":64,\"signed\":false,\"value\":" +
               std::to_string(tree_to_uhwi(literal)) + '}';
    else {
        // This CPU value belongs to this write, even if the source length
        // changes before an old-value consumer or inverse is emitted.
        tree captured =
            build_decl(loc,
                       VAR_DECL,
                       get_identifier(("__cket_patch_mask_" + std::to_string(next_id)).c_str()),
                       long_long_unsigned_type_node);
        DECL_CONTEXT(captured) = active_function;
        DECL_ARTIFICIAL(captured) = 1;
        // Old-value views can outlive this CPU arm or value-program block.
        // Bind the capture in the function's generated outer lexical scope.
        DECL_CHAIN(captured) = cpu_patch_locals;
        cpu_patch_locals = captured;
        tree initializer = fold_convert(long_long_unsigned_type_node, bit_mask);
        DECL_INITIAL(captured) =
            cpu_branches.empty() ? initializer : build_zero_cst(long_long_unsigned_type_node);
        tree declaration = build1(DECL_EXPR, void_type_node, captured);
        if (cpu_branches.empty())
            append(list, declaration);
        else {
            // An unexecuted CPU arm has a zero write mask. Old-value views
            // must not read an uninitialized branch-local capture.
            cpu_branches.front()->prefix.push_back(declaration);
            append(
                list,
                build2_loc(loc, MODIFY_EXPR, long_long_unsigned_type_node, captured, initializer));
        }
        mask = cpu_parameter(captured);
        mask_parameters.insert(cpu_parameter_ids.at(captured));
    }
    std::string selector_field, effective_mask = mask;
    std::set<unsigned> mask_sources;
    if (quantum_mask) {
        auto &selector = variables.at(strip(quantum_mask));
        consume(selector);
        selector.optional_definition = selector.runtime_history = true;
        selector_field = ",\"mask_register\":" + std::to_string(selector.id);
        mask_sources.insert(selector.id);
        effective_mask = "{\"op\":\"band\",\"bits\":64,\"signed\":false,\"args\":[" + mask +
                         ",{\"op\":\"cast\",\"bits\":64,\"signed\":false,\"args\":[" +
                         register_expression(selector) + "]}]}";
    }
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    unsigned history = next_id++;
    append(list,
           emit_cpu_storage("{\"op\":\"qalloc\",\"id\":" + std::to_string(history) +
                                ",\"width\":" + std::to_string(var.width) + ",\"signed\":" +
                                (var.is_signed ? "true" : "false") + ",\"ancilla\":true}",
                            loc,
                            history,
                            true));
    active_cpu_parameters.swap(parameters);
    append(list,
           emit_operation("{\"op\":\"qpatch\",\"id\":" + std::to_string(var.id) +
                              ",\"history\":" + std::to_string(history) + ",\"bit_mask\":" + mask +
                              // A captured quantum mask already includes the
                              // enclosing controls. Keeping them twice would
                              // retain decisions even in zero-mask sectors.
                              ",\"expr\":" + expr + selector_field +
                              (quantum_mask ? ",\"controls\":[]" : control_json()) + '}',
                          loc));
    rebind_guarded_saves(var, history, effective_mask, mask_parameters, mask_sources);
    for (unsigned source : deps)
        taint_uniform(source);
    append(list,
           emit_operation("{\"op\":\"qretain\",\"id\":" + std::to_string(history) + '}', loc));
    Variable previous{};
    previous.id = history;
    previous.width = var.width;
    previous.is_signed = var.is_signed;
    previous.lowered = previous.history = previous.optional_definition = previous.runtime_history =
        true;
    previous.decl =
        build_decl(loc, VAR_DECL, get_identifier("__cket_patch_history"), TREE_TYPE(var.decl));
    variables.emplace(previous.decl, previous);
    var.derived = false;
    var.optional_definition = var.runtime_history = true;
    var.dependencies.clear();
    var.creation.clear();
    var.measured = var.clean = var.basis_known = var.pristine_uniform = false;
    var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
    ++var.epoch;
}

void guarded_assignment(Variable &var,
                        const std::string &expr,
                        const std::set<unsigned> &deps,
                        location_t loc,
                        tree *list) {
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    materialize_assignment_borrows(var.id, loc, list);
    unsigned history = next_id++;
    std::set<unsigned> sources = deps;
    std::string zero = "{\"op\":\"const\",\"bits\":" + std::to_string(var.width) +
                       ",\"signed\":" + (var.is_signed ? "true" : "false") +
                       (var.is_float ? ",\"float\":true" : "") + ",\"value\":0}";
    std::string value =
        select_controls(expr, zero, var.width, var.is_signed, sources, var.is_float);
    append(list,
           emit_cpu_storage("{\"op\":\"qalloc\",\"id\":" + std::to_string(history) +
                                ",\"width\":" + std::to_string(var.width) +
                                ",\"signed\":" + (var.is_signed ? "true" : "false") +
                                (var.is_float ? ",\"float\":true" : "") + ",\"ancilla\":true}",
                            loc,
                            history,
                            true));
    active_cpu_parameters.swap(parameters);
    append(list,
           emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(history) +
                              ",\"expr\":" + value + '}',
                          loc));
    append(list,
           emit_operation("{\"op\":\"qmaterialize\",\"id\":" + std::to_string(history) +
                              ",\"optional\":false}",
                          loc));
    for (unsigned source : sources)
        taint_uniform(source);
    // Inactive: |old,0> stays |old,0>. Active: |old,f> becomes |f,old>.
    // Selecting old into a fresh public output would dephase an inactive
    // unknown destination by making another correlated basis-value copy.
    append(list,
           emit_operation("{\"op\":\"qswap\",\"id\":" + std::to_string(var.id) + ",\"other\":" +
                              std::to_string(history) + ",\"rebind\":true" + control_json() + '}',
                          loc));
    rebind_guarded_saves(var, history);
    append(list,
           emit_operation("{\"op\":\"qretain\",\"id\":" + std::to_string(history) + '}', loc));
    Variable previous{};
    previous.id = history;
    previous.width = var.width;
    previous.is_signed = var.is_signed;
    previous.is_float = var.is_float;
    previous.lowered = previous.history = previous.optional_definition = previous.runtime_history =
        true;
    previous.decl =
        build_decl(loc, VAR_DECL, get_identifier("__cket_guarded_history"), TREE_TYPE(var.decl));
    variables.emplace(previous.decl, previous);
    var.derived = false;
    var.optional_definition = var.runtime_history = true;
    var.dependencies.clear();
    var.creation.clear();
    var.measured = var.clean = var.basis_known = var.pristine_uniform = false;
    var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
    ++var.epoch;
}

void versioned_assignment(Variable &var,
                          const std::string &expr,
                          const std::set<unsigned> &deps,
                          location_t loc,
                          tree *list) {
    if (!controls.empty() && (!var.basis_known || var.derived || dependent(var.id))) {
        guarded_assignment(var, expr, deps, loc, list);
        return;
    }
    if (runtime_memory_depth || dynamic_depth > cpu_branches.size()) {
        std::set<unsigned> sources = deps;
        std::string value = select_controls(
            expr, register_expression(var), var.width, var.is_signed, sources, var.is_float);
        append(list,
               emit_operation("{\"op\":\"qassign\",\"id\":" + std::to_string(var.id) +
                                  ",\"expr\":" + value + '}',
                              loc));
        // The previous owner now has a private runtime identity. Existing
        // recipes must use their concrete saved definitions after relabeling.
        for (auto &entry : variables)
            if (entry.second.lowered && !entry.second.moved)
                entry.second.optional_definition = true;
        sources.erase(var.id);
        var.dependencies = sources;
        var.creation.clear();
        var.derived = var.runtime_history = true;
        var.measured = var.clean = var.basis_known = var.pristine_uniform = false;
        var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
        ++var.epoch;
        return;
    }
    unsigned old_id = var.id, new_id = next_id++;
    std::set<unsigned> sources = deps;
    std::string value = expr;
    if (!controls.empty()) {
        sources.insert(old_id);
        std::string inactive = register_expression(var);
        value = select_controls(value, inactive, var.width, var.is_signed, sources, var.is_float);
    }
    Variable previous = var;
    previous.history = true;
    previous.name += ".history." + std::to_string(old_id);
    previous.decl =
        build_decl(loc, VAR_DECL, get_identifier(previous.name.c_str()), TREE_TYPE(var.decl));
    variables.emplace(previous.decl, previous);
    remaining[new_id] = remaining[old_id];
    remaining[old_id] = 0;
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    append(list,
           emit_cpu_storage(
               "{\"op\":\"qretain\",\"id\":" + std::to_string(old_id) + '}', loc, old_id, false));
    append(list,
           emit_cpu_storage("{\"op\":\"qalloc\",\"id\":" + std::to_string(new_id) +
                                ",\"width\":" + std::to_string(var.width) +
                                ",\"signed\":" + (var.is_signed ? "true" : "false") +
                                (var.is_float ? ",\"float\":true" : "") + ",\"ancilla\":true}",
                            loc,
                            new_id,
                            true));
    active_cpu_parameters.swap(parameters);
    append(list,
           emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(new_id) +
                              ",\"expr\":" + value + '}',
                          loc));
    var.id = new_id;
    var.derived = true;
    var.optional_definition = !cpu_branches.empty();
    var.history = false;
    var.dependencies = sources;
    var.creation = value;
    var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
    var.measured = var.clean = var.basis_known = var.pristine_uniform = false;
    ++var.epoch;
}

#include "quantum_lifetimes.inc"

tree lower_node(tree value);

void invalidate_cpu_ranges() {
    for (auto &entry : variables) {
        auto &v = entry.second;
        if (!v.lowered || v.released || v.moved || v.derived)
            continue;
        v.basis_known = v.pristine_uniform = false;
        v.range_max = v.width == 64 ? UINT64_MAX : ((uint64_t{1} << v.width) - 1);
    }
}

void merge_cpu_paths(const std::map<tree, Variable> &left,
                     const std::map<tree, Variable> &right,
                     location_t loc) {
    variables = left;
    for (auto &entry : variables) {
        auto other = right.find(entry.first);
        auto &a = entry.second;
        if (other == right.end()) {
            error_at(loc, "|c>: quantum storage must have a compatible owner on every CPU path");
            continue;
        }
        const auto &b = other->second;
        if (a.private_capture && b.private_capture && !a.lowered && b.lowered &&
            b.optional_definition) {
            a = b;
            a.creation.clear();
            continue;
        }
        bool runtime = a.runtime_history || b.runtime_history;
        if (a.id != b.id || a.lowered != b.lowered || a.moved != b.moved ||
            a.released != b.released ||
            (!runtime && (a.derived != b.derived || a.dependencies != b.dependencies)))
            error_at(loc, "|c>: CPU paths disagree on quantum ownership or inverse dependencies");
        if (runtime) {
            a.runtime_history = true;
            a.derived |= b.derived;
            a.dependencies.insert(b.dependencies.begin(), b.dependencies.end());
            a.dependencies.erase(a.id);
            a.creation.clear();
        }
        a.optional_definition |= b.optional_definition;
        a.measured = a.measured && b.measured;
        a.clean = a.clean && b.clean;
        a.basis_known = a.basis_known && b.basis_known && a.lower == b.lower;
        a.pristine_uniform = a.pristine_uniform && b.pristine_uniform && a.epoch == b.epoch;
        a.range_max = std::max(a.range_max, b.range_max);
        a.epoch = std::max(a.epoch, b.epoch);
    }
}

std::map<unsigned, unsigned> branch_uses(tree value) {
    auto saved_remaining = remaining;
    auto saved_saves = counted_saves;
    remaining.clear();
    counted_saves.clear();
    if (value)
        walk_tree(&value, count_uses, nullptr, nullptr);
    auto result = remaining;
    remaining = std::move(saved_remaining);
    counted_saves = std::move(saved_saves);
    return result;
}

void merge_cpu_versions(const std::map<tree, Variable> &incoming,
                        const std::map<tree, Variable> &left,
                        const std::map<tree, Variable> &right,
                        const std::map<unsigned, unsigned> &after,
                        tree choice,
                        location_t loc,
                        tree *join) {
    variables = incoming;
    bool transferred = false;
    for (auto &entry : variables) {
        auto l = left.find(entry.first), r = right.find(entry.first);
        if (l == left.end() || r == right.end()) {
            error_at(loc, "|c>: CPU paths require compatible scalar owners");
            continue;
        }
        const auto &a = l->second, &b = r->second;
        unsigned uses = after.count(entry.second.id) ? after.at(entry.second.id) : 0;
        if (a.private_capture && b.private_capture && a.id == b.id && a.lowered != b.lowered) {
            auto &merged = entry.second;
            merged = a.lowered ? a : b;
            merged.optional_definition = merged.runtime_history = true;
            merged.creation.clear();
            continue;
        }
        if (a.lowered != b.lowered || a.moved != b.moved || a.released != b.released ||
            a.width != b.width || a.is_signed != b.is_signed) {
            error_at(loc, "|c>: CPU paths disagree on quantum ownership");
            continue;
        }
        auto &merged = entry.second;
        if (a.id == b.id) {
            bool runtime = a.runtime_history || b.runtime_history;
            if (!runtime && (a.derived != b.derived || a.dependencies != b.dependencies)) {
                error_at(loc, "|c>: CPU paths disagree on inverse dependencies");
                continue;
            }
            merged = a;
            if (runtime) {
                merged.runtime_history = merged.optional_definition = true;
                merged.derived |= b.derived;
                merged.dependencies.insert(b.dependencies.begin(), b.dependencies.end());
                merged.dependencies.erase(merged.id);
                merged.creation.clear();
            }
            merged.optional_definition |= b.optional_definition;
            merged.measured &= b.measured;
            merged.clean &= b.clean;
            merged.basis_known &= b.basis_known && a.lower == b.lower;
            merged.pristine_uniform &= b.pristine_uniform && a.epoch == b.epoch;
            merged.range_max = std::max(a.range_max, b.range_max);
            merged.epoch = std::max(a.epoch, b.epoch);
        } else {
            transferred = true;
            if (!a.lowered || a.moved || a.released || a.measured || b.measured) {
                error_at(loc, "|c>: CPU version joins require unmeasured available scalar owners");
                continue;
            }
            unsigned id = next_id++;
            std::string predicate = cpu_parameter(choice);
            append(join,
                   emit_operation("{\"op\":\"qphi\",\"id\":" + std::to_string(id) +
                                      ",\"width\":" + std::to_string(a.width) +
                                      ",\"signed\":" + (a.is_signed ? "true" : "false") +
                                      ",\"sources\":[" + std::to_string(a.id) + ',' +
                                      std::to_string(b.id) + "],\"condition\":" + predicate + '}',
                                  loc));
            merged = a;
            merged.id = id;
            merged.creation.clear();
            merged.dependencies.insert(b.dependencies.begin(), b.dependencies.end());
            merged.derived = a.derived || b.derived;
            merged.optional_definition = true;
            merged.history = false;
            merged.measured = merged.clean = merged.basis_known = merged.pristine_uniform = false;
            merged.range_max = a.width == 64 ? UINT64_MAX : ((uint64_t{1} << a.width) - 1);
            merged.epoch = std::max(a.epoch, b.epoch) + 1;
        }
        remaining[merged.id] = uses;
    }
    std::set<unsigned> owners;
    for (const auto &entry : variables)
        if (!entry.second.moved && !entry.second.released)
            owners.insert(entry.second.id);
    std::map<unsigned, Variable> history;
    for (const auto *path : {&left, &right})
        for (const auto &entry : *path) {
            const auto &var = entry.second;
            if (!var.lowered || var.moved || var.released || owners.count(var.id))
                continue;
            auto found = history.find(var.id);
            if (found == history.end())
                history.emplace(var.id, var);
            else
                found->second.dependencies.insert(var.dependencies.begin(), var.dependencies.end());
        }
    for (auto &entry : history) {
        auto &var = entry.second;
        var.history = true;
        var.optional_definition = true;
        var.name += ".cpu.history." + std::to_string(var.id);
        var.decl = build_decl(loc, VAR_DECL, get_identifier(var.name.c_str()), TREE_TYPE(var.decl));
        variables.emplace(var.decl, var);
        remaining[var.id] = 0;
        const auto &branch = *cpu_branches.front();
        if (branch.incoming.count(var.id) || branch.allocations.count(var.id))
            append(join,
                   emit_cpu_storage("{\"op\":\"qretain\",\"id\":" + std::to_string(var.id) + '}',
                                    loc,
                                    var.id,
                                    false));
    }
    // A transfer can relabel inputs of existing saved definitions. Runtime
    // cleanup follows those exact definitions, including branch-local ones.
    if (transferred)
        for (auto &entry : variables)
            if (entry.second.lowered && !entry.second.moved)
                entry.second.optional_definition = true;
}

tree lower_quantum_decl(Variable &var) {
    if (dynamic_depth || (!controls.empty() && !var.expression_init && !var.classical_init &&
                          !(var.basis_known && var.lower == var.upper))) {
        error_at(
            at(var.decl),
            "|c>: quantum allocation inside a controlled branch or loop needs a proven lifetime and is not supported yet");
        return NULL_TREE;
    }
    if (saw_return) {
        error_at(at(var.decl), "|c>: quantum preparation after return is unreachable");
        return NULL_TREE;
    }
    tree list = alloc_stmt_list();
    tree init = strip(var.original_init);
    // A change of integer representation computes a value and preserves its
    // source. Only a compatible representation can transfer the owner.
    if (var.expression_init && quantum(init) && variables.at(init).width == var.width &&
        variables.at(init).is_signed == var.is_signed &&
        variables.at(init).is_float == var.is_float) {
        auto &src = variables.at(init);
        if (!src.lowered || src.released || src.moved ||
            TYPE_MAIN_VARIANT(TREE_TYPE(src.decl)) != TYPE_MAIN_VARIANT(TREE_TYPE(var.decl))) {
            error_at(at(var.decl),
                     "|c>: quantum move requires available storage with the same C type");
            return list;
        }
        consume(src);
        unsigned unused_id = var.id;
        remaining[src.id] += remaining[unused_id];
        remaining[unused_id] = 0;
        var.id = src.id;
        var.lowered = true;
        var.range_max = src.range_max;
        var.derived = src.derived;
        var.optional_definition = src.optional_definition;
        var.runtime_history = src.runtime_history;
        var.creation = src.creation;
        var.dependencies = src.dependencies;
        var.lower = src.lower;
        var.upper = src.upper;
        var.epoch = src.epoch;
        var.basis_known = src.basis_known;
        var.pristine_uniform = src.pristine_uniform;
        var.measured = src.measured;
        var.clean = src.clean;
        src.moved = true;
        append(&list,
               emit_operation("{\"op\":\"qmove\",\"id\":" + std::to_string(var.id) +
                                  ",\"from\":" + json(src.name) + ",\"to\":" + json(var.name) + '}',
                              at(var.decl)));
        DECL_INITIAL(var.decl) = build_zero_cst(TREE_TYPE(var.decl));
        append(&list, build1(DECL_EXPR, void_type_node, var.decl));
        return list;
    }
    // find transfers ownership of its input register: no allocation/copy.
    if (var.expression_init && (intrinsic(init) == "find" || intrinsic(init) == "find_known")) {
        tree source = strip(CALL_EXPR_ARG(init, 0));
        auto found = variables.find(source);
        if (found == variables.end() || !found->second.lowered ||
            TYPE_MAIN_VARIANT(TREE_TYPE(found->second.decl)) !=
                TYPE_MAIN_VARIANT(TREE_TYPE(var.decl)) ||
            dependent(found->second.id)) {
            error_at(at(var.decl),
                     "|c>: find requires an independent quantum input of the same C type");
            return list;
        }
        auto &src = found->second;
        consume(src);
        std::set<unsigned> deps;
        std::string predicate = expression(CALL_EXPR_ARG(init, 1), deps);
        if (deps != std::set<unsigned>{src.id} || src.is_float || var.is_float || src.epoch ||
            !src.pristine_uniform) {
            error_at(
                at(var.decl),
                "|c>: find currently requires an unchanged uniform [a,a+2^k-1] input and a pure predicate on that input");
            return list;
        }
        unsigned unused_id = var.id;
        remaining[src.id] += remaining[unused_id];
        remaining[unused_id] = 0;
        var.id = src.id;
        var.lowered = true;
        var.range_max = src.range_max;
        var.lower = src.lower;
        var.upper = src.upper;
        src.moved = true;
        uint64_t solutions = 1;
        uint64_t span = src.upper - src.lower;
        if (intrinsic(init) == "find_known") {
            tree count = strip(CALL_EXPR_ARG(init, 2));
            if (TREE_CODE(count) != INTEGER_CST || !tree_fits_uhwi_p(count) ||
                !(solutions = tree_to_uhwi(count)) || (span < UINT64_MAX && solutions > span + 1))
                error_at(at(init), "|c>: find_known requires a constant solution count in 1..N");
        }
        append(&list,
               emit_operation(
                   "{\"op\":\"qfind\",\"id\":" + std::to_string(var.id) +
                       (src.lower != 0 ? ",\"lower\":" + interval_bound_json(
                                                             src.lower, src.width, src.is_signed)
                                       : "") +
                       ",\"upper\":" + interval_bound_json(src.upper, src.width, src.is_signed) +
                       ",\"solutions\":" + std::to_string(solutions) +
                       ",\"predicate\":" + predicate + '}',
                   at(var.decl)));
        if (src.name != var.name)
            append(&list,
                   emit_operation("{\"op\":\"qmove\",\"id\":" + std::to_string(var.id) +
                                      ",\"from\":" + json(src.name) + ",\"to\":" + json(var.name) +
                                      '}',
                                  at(var.decl)));
        DECL_INITIAL(var.decl) = build_zero_cst(TREE_TYPE(var.decl));
        append(&list, build1(DECL_EXPR, void_type_node, var.decl));
        return list;
    }
    append(&list,
           emit_operation(
               "{\"op\":\"qalloc\",\"id\":" + std::to_string(var.id) +
                   ",\"name\":" + json(var.name) + ",\"width\":" + std::to_string(var.width) +
                   ",\"signed\":" + (var.is_signed ? "true" : "false") +
                   (var.is_float ? ",\"float\":true" : "") + ",\"ancilla\":" +
                   (var.expression_init || !controls.empty() || auto_clean_zeros.count(var.decl)
                        ? "true"
                        : "false") +
                   '}',
               at(var.decl)));
    var.lowered = true;
    if (var.expression_init || !controls.empty() ||
        (auto_clean_zeros.count(var.decl) && var.basis_known && var.lower == var.upper)) {
        if (var.expression_init) {
            var.creation =
                cast_result(evaluate_expression(var.original_init, var.dependencies, &list), var);
            // Heap register identities are resolved by qbind at execution time.
            // Their saved inverse still borrows the resolved engine registers.
            tree probe = var.original_init;
            auto heap_read = [](tree *node, int *walk, void *) -> tree {
                if (quantum_heap_accesses.count(*node) || quantum_heap_byte_reads.count(*node))
                    return *node;
                if (DECL_P(*node) || TYPE_P(*node))
                    *walk = 0;
                return NULL_TREE;
            };
            if (var.dependencies.empty() &&
                !walk_tree_without_duplicates(&probe, heap_read, nullptr))
                error_at(
                    at(var.decl),
                    "|c>: quantum initializer must be constant, superposition, or a supported quantum expression");
        } else if (var.classical_init) {
            var.creation = cpu_parameter(var.original_init);
        } else {
            var.creation = "{\"op\":\"const\",\"bits\":" + std::to_string(var.width) +
                           ",\"signed\":" + (var.is_signed ? "true" : "false") +
                           ",\"value\":" + std::to_string(var.lower) + '}';
        }
        var.derived = true;
        if (!controls.empty()) {
            var.basis_known = false;
            var.clean = false;
            for (const auto &c : controls)
                var.dependencies.insert(c.first);
        }
        append(&list,
               emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(var.id) +
                                  ",\"expr\":" + var.creation + control_json() + '}',
                              at(var.decl)));
    } else if (var.classical_init) {
        std::string value = cpu_parameter(var.original_init);
        append(&list,
               emit_operation("{\"op\":\"qprepare\",\"id\":" + std::to_string(var.id) +
                                  ",\"expr\":" + value + '}',
                              at(var.decl)));
    } else {
        append(&list,
               emit_operation(
                   "{\"op\":\"qprepare\",\"id\":" + std::to_string(var.id) +
                       ",\"lower\":" + interval_bound_json(var.lower, var.width, var.is_signed) +
                       ",\"upper\":" + interval_bound_json(var.upper, var.width, var.is_signed) +
                       '}',
                   at(var.decl)));
    }
    if (!TREE_STATIC(var.decl)) {
        DECL_INITIAL(var.decl) = build_zero_cst(TREE_TYPE(var.decl));
        append(&list, build1(DECL_EXPR, void_type_node, var.decl));
    }
    return list;
}

tree lower_indexed_operation(
    tree selection, const char *operation, tree argument, bool inverse, location_t loc) {
    const auto &access = quantum_indexed_accesses.at(selection);
    // Operand measurements happen before the selected operation. Record that
    // order in the IR and update ownership after those operand effects.
    tree lowered_index = save_expr(lower_node(access.index));
    tree lowered_argument = argument ? save_expr(lower_node(argument)) : constant(0);
    tree list = alloc_stmt_list();
    append(&list, lowered_index);
    if (argument)
        append(&list, lowered_argument);
    cleanup(&list);
    if (!controls.empty() || saw_return || access.readonly) {
        error_at(
            loc,
            "|c>: indexed operation requires classical control and a compatible mutable borrow");
        return constant(0);
    }
    std::string ids = "[";
    for (tree storage : access.elements) {
        auto &var = variables.at(storage);
        if (!var.lowered || var.moved || var.released || var.derived || dependent(var.id) ||
            readonly_quantum_borrows.count(storage)) {
            error_at(
                loc,
                "|c>: indexed access needs available storage without pending cleanup dependencies");
            return constant(0);
        }
        consume(var);
        taint_uniform(var.id);
        if (ids.size() > 1)
            ids += ',';
        ids += std::to_string(var.id);
        var.clean = var.basis_known = var.pristine_uniform = false;
        if (std::string(operation) != "qmeasure" && std::string(operation) != "qreset")
            var.measured = false;
        var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
        ++var.epoch;
    }
    ids += ']';
    bool dynamic = argument != NULL_TREE;
    std::string action = "{\"op\":" + json(operation) +
                         ",\"id\":" + std::to_string(variables.at(access.elements.front()).id);
    if (dynamic)
        action += ",\"dynamic\":true";
    if (std::string(operation) == "qfourier")
        action += std::string(",\"inverse\":") + (inverse ? "true" : "false");
    action += '}';
    std::string text = "{\"op\":\"qindexed\",\"ids\":" + ids + ",\"action\":" + action + '}';
    instructions.push_back(text);
    if (!apply_index_fn) {
        apply_index_fn = build_fn_decl("__cket_apply_index",
                                       build_function_type_list(long_long_unsigned_type_node,
                                                                build_pointer_type(char_type_node),
                                                                long_long_unsigned_type_node,
                                                                long_long_unsigned_type_node,
                                                                long_long_unsigned_type_node,
                                                                NULL_TREE));
        TREE_PUBLIC(apply_index_fn) = DECL_EXTERNAL(apply_index_fn) =
            DECL_ARTIFICIAL(apply_index_fn) = 1;
    }
    tree call = build_call_expr_loc(
        loc,
        apply_index_fn,
        4,
        build_string_literal(text.size() + 1, text.c_str()),
        lowered_index,
        constant(dynamic ? 1 : 0),
        dynamic ? fold_convert(long_long_unsigned_type_node, lowered_argument) : constant(0));
    tree sequence = call;
    std::vector<tree> prefix;
    for (auto it = tsi_start(list); !tsi_end_p(it); tsi_next(&it))
        prefix.push_back(tsi_stmt(it));
    for (auto it = prefix.rbegin(); it != prefix.rend(); ++it)
        sequence = build2(COMPOUND_EXPR, TREE_TYPE(call), *it, sequence);
    return sequence;
}

// Conversion chains preserve a storage measurement only when every cast
// preserves all of its bits and the result has the same width. A narrowing
// cast followed by widening must instead observe the computed expression.
tree measurement_storage(tree value, tree result_type) {
    tree storage = strip(value);
    unsigned width = 0;
    bool fl = false;
    if (quantum(storage)) {
        width = TYPE_PRECISION(TREE_TYPE(storage));
        fl = SCALAR_FLOAT_TYPE_P(TREE_TYPE(storage));
    } else if (selected_storage(storage)) {
        tree elem = quantum_indexed_accesses.at(selected_storage(storage)).elements.front();
        width = TYPE_PRECISION(TREE_TYPE(elem));
        fl = SCALAR_FLOAT_TYPE_P(TREE_TYPE(elem));
    }
    if (!width || !(INTEGRAL_TYPE_P(result_type) || SCALAR_FLOAT_TYPE_P(result_type)) ||
        fl != SCALAR_FLOAT_TYPE_P(result_type) || TYPE_PRECISION(result_type) != width)
        return NULL_TREE;
    while (CONVERT_EXPR_P(value) || TREE_CODE(value) == NON_LVALUE_EXPR) {
        if (!TREE_TYPE(value) || SCALAR_FLOAT_TYPE_P(TREE_TYPE(value)) != fl ||
            TYPE_PRECISION(TREE_TYPE(value)) < width)
            return NULL_TREE;
        value = TREE_OPERAND(value, 0);
    }
    return storage;
}

tree prefixed_value(tree list, tree result) {
    for (auto it = tsi_last(list); !tsi_end_p(it); tsi_prev(&it))
        result = build2(COMPOUND_EXPR, TREE_TYPE(result), tsi_stmt(it), result);
    return result;
}

// A conservative nonnegative bound can omit provably zero high result bits.
// Original typed arithmetic still checks C definedness before this narrowing.
bool observation_bound(tree value, uint64_t &bound, unsigned depth = 0) {
    if (!value || depth > 128 || !INTEGRAL_TYPE_P(TREE_TYPE(value)))
        return false;
    auto code = TREE_CODE(value);
    unsigned width = TYPE_PRECISION(TREE_TYPE(value));
    if (!width || width > 64)
        return false;
    uint64_t maximum = width == 64 ? UINT64_MAX : ((uint64_t{1} << width) - 1);
    if (!TYPE_UNSIGNED(TREE_TYPE(value)))
        maximum >>= 1;
    if (code == INTEGER_CST) {
        if (!tree_fits_uhwi_p(value))
            return false;
        bound = tree_to_uhwi(value);
        return bound <= maximum;
    }
    if (TREE_CODE_CLASS(code) == tcc_comparison || code == TRUTH_NOT_EXPR ||
        code == TRUTH_ANDIF_EXPR || code == TRUTH_ORIF_EXPR || code == TRUTH_AND_EXPR ||
        code == TRUTH_OR_EXPR || code == TRUTH_XOR_EXPR ||
        TREE_CODE(TREE_TYPE(value)) == BOOLEAN_TYPE) {
        bound = 1;
        return true;
    }
    if (code == SAVE_EXPR || code == NON_LVALUE_EXPR)
        return observation_bound(TREE_OPERAND(value, 0), bound, depth + 1);
    if (code == COMPOUND_EXPR)
        return observation_bound(TREE_OPERAND(value, 1), bound, depth + 1);
    if (CONVERT_EXPR_P(value)) {
        if (!observation_bound(TREE_OPERAND(value, 0), bound, depth + 1))
            return false;
        if (TYPE_UNSIGNED(TREE_TYPE(value)))
            bound = std::min(bound, maximum);
        return bound <= maximum;
    }
    if (quantum(value)) {
        const auto &source = variables.at(value);
        bound = source.basis_known ? source.lower : source.range_max;
        return bound <= maximum;
    }
    if (code == VAR_DECL && TYPE_UNSIGNED(TREE_TYPE(value))) {
        bound = maximum;
        return true;
    }
    uint64_t a, b;
    if (code == COND_EXPR) {
        if (!observation_bound(TREE_OPERAND(value, 1), a, depth + 1) ||
            !observation_bound(TREE_OPERAND(value, 2), b, depth + 1))
            return false;
        bound = std::max(a, b);
        return bound <= maximum;
    }
    if (!EXPR_P(value) || TREE_OPERAND_LENGTH(value) != 2 ||
        !observation_bound(TREE_OPERAND(value, 0), a, depth + 1) ||
        !observation_bound(TREE_OPERAND(value, 1), b, depth + 1))
        return false;
    if (a > maximum || b > maximum)
        return false;
    switch (code) {
    case PLUS_EXPR:
        if (a > maximum - b)
            return false;
        bound = a + b;
        return true;
    case MULT_EXPR:
        if (b && a > maximum / b)
            return false;
        bound = a * b;
        return true;
    case TRUNC_DIV_EXPR:
        // This bounds defined evaluations. The original typed expression
        // still rejects a reachable zero divisor, including in lazy arms.
        bound = a;
        return true;
    case TRUNC_MOD_EXPR:
        bound = b ? std::min(a, b - 1) : 0;
        return true;
    case BIT_AND_EXPR:
        bound = std::min(a, b);
        return true;
    default:
        return false;
    }
}

tree lower_expression_measurement(tree value) {
    tree input = CALL_EXPR_ARG(value, 0), type = TYPE_MAIN_VARIANT(TREE_TYPE(value));
    bool is_float = SCALAR_FLOAT_TYPE_P(type);
    if (!has_quantum(input) ||
        (!is_float && (!INTEGRAL_TYPE_P(type) || TYPE_PRECISION(type) > 64)) ||
        (is_float && TYPE_PRECISION(type) != 32 && TYPE_PRECISION(type) != 64)) {
        error_at(at(value),
                 is_float ? "|c>: measurement requires a quantum floating-point expression"
                          : "|c>: measurement requires a quantum integer expression");
        return constant(0);
    }
    Variable temporary{};
    temporary.id = next_id++;
    temporary.width = TYPE_PRECISION(type);
    temporary.is_float = is_float;
    temporary.is_signed = !is_float && !TYPE_UNSIGNED(type);
    temporary.name = "__cket_observation_" + std::to_string(temporary.id);
    temporary.decl = build_decl(at(value), VAR_DECL, get_identifier(temporary.name.c_str()), type);
    variables.emplace(temporary.decl, temporary);
    auto &owner = variables.at(temporary.decl);
    tree list = alloc_stmt_list();
    std::string expression_value = evaluate_expression(input, owner.dependencies, &list);
    uint64_t bound;
    if (!owner.is_float && observation_bound(input, bound)) {
        unsigned needed = 1;
        while (needed < 64 && (bound >> needed))
            ++needed;
        if (needed < owner.width) {
            owner.width = needed;
            owner.is_signed = false;
        }
    }
    owner.range_max = owner.width == 64 ? UINT64_MAX : ((uint64_t{1} << owner.width) - 1);
    owner.lowered = owner.clean = true;
    owner.derived = true;
    owner.creation = cast_result(expression_value, owner);
    std::set<unsigned> parameters;
    parameters.swap(active_cpu_parameters);
    append(&list,
           emit_operation("{\"op\":\"qalloc\",\"id\":" + std::to_string(owner.id) +
                              ",\"width\":" + std::to_string(owner.width) +
                              ",\"signed\":" + (owner.is_signed ? "true" : "false") +
                              (owner.is_float ? ",\"float\":true" : "") + ",\"ancilla\":true}",
                          at(value)));
    active_cpu_parameters.swap(parameters);
    owner.clean = false;
    append(&list,
           emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(owner.id) +
                              ",\"expr\":" + owner.creation + '}',
                          at(value)));
    owner.measured = owner.pending_destruction = true;
    taint_uniform(owner.id);
    if (!observe_fn)
        observe_fn = runtime_function("__cket_observe", 1);
    tree measured = save_expr(build_call_expr_loc(at(value), observe_fn, 1, constant(owner.id)));
    instructions.push_back("{\"op\":\"qobserve\",\"id\":" + std::to_string(owner.id) +
                           ",\"result\":\"m" + std::to_string(next_measurement++) +
                           "\",\"width\":" + std::to_string(owner.width) + '}');
    append(&list, measured);
    append(&list, emit_operation(inverse_operation(owner.id, owner.creation), at(value)));
    append(
        &list,
        emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(owner.id) + '}', at(value)));
    owner.pending_destruction = false;
    owner.released = true;
    if (!dynamic_depth) {
        // Dead inputs may end as retained joint outputs. Live inputs retain
        // their owner; no extra channel closes an observation's input lifetime.
        std::set<unsigned> ancestors = owner.dependencies;
        bool changed;
        do {
            changed = false;
            for (const auto &entry : variables)
                if (ancestors.count(entry.second.id))
                    for (unsigned parent : entry.second.dependencies)
                        changed |= ancestors.insert(parent).second;
        } while (changed);
        for (auto &entry : variables) {
            auto &source = entry.second;
            if (ancestors.count(source.id) && source.lowered && !source.derived &&
                !source.measured && !source.released && !source.moved && !source.history &&
                !remaining[source.id]) {
                source.history = true;
                append(
                    &list,
                    emit_operation("{\"op\":\"qretain\",\"id\":" + std::to_string(source.id) + '}',
                                   at(value)));
            }
        }
    }
    cleanup(&list);
    tree result = measured;
    if (is_float) {
        tree bits_type =
            TYPE_PRECISION(type) == 32 ? unsigned_type_node : long_long_unsigned_type_node;
        result = build1_loc(
            at(value), VIEW_CONVERT_EXPR, TREE_TYPE(value), fold_convert(bits_type, measured));
    } else
        result = fold_convert(TREE_TYPE(value), measured);
    return prefixed_value(list, result);
}

tree lower_node(tree value) {
    if (!value)
        return value;
    if (cpu_guarded_captures.count(value))
        return value;
    auto code = TREE_CODE(value);
    if (!controls.empty() && cpu_argument_captures.count(value)) {
        if (!pure_cpu_capture(value)) {
            error_at(at(value),
                     "|c>: classical function arguments under coherent control must be pure");
            return value;
        }
        return guarded_cpu_binding(value, at(value), false, true);
    }
    if ((code == MODIFY_EXPR || code == INIT_EXPR) &&
        procedure_cpu_flags.count(strip(TREE_OPERAND(value, 0)))) {
        tree source = strip(TREE_OPERAND(value, 1));
        if (TREE_CODE(source) != INTEGER_CST || !integer_zerop(source))
            error_at(at(value),
                     "|c>: private procedure exit flags only accept a return transition");
        return value;
    }
    auto cpu_update = coherent_cpu_updates.find(value);
    if (!controls.empty() && cpu_update != coherent_cpu_updates.end() &&
        coherent_cpu_locals.count(cpu_update->second))
        return build3_loc(at(value),
                          COND_EXPR,
                          void_type_node,
                          coherent_cpu_enabled(at(value)),
                          fold_convert(void_type_node, value),
                          build_empty_stmt(at(value)));
    if (quantum_native_memory.count(value))
        return lower_native_memory(value);
    if ((CONVERT_EXPR_P(value) || code == NON_LVALUE_EXPR) &&
        quantum_native_memory.count(strip(value)))
        return fold_convert(TREE_TYPE(value), lower_native_memory(strip(value)));
    if ((code == MODIFY_EXPR || code == INIT_EXPR) &&
        quantum_heap_pointers.count(strip(TREE_OPERAND(value, 0)))) {
        if (!controls.empty()) {
            error_at(at(value), "|c>: a classical heap pointer cannot be assigned coherently");
            return value;
        }
        TREE_OPERAND(value, 1) = lower_node(TREE_OPERAND(value, 1));
        return value;
    }
    if (quantum_heap_updates.count(value))
        return lower_heap_effect(value);
    if ((CONVERT_EXPR_P(value) || code == NON_LVALUE_EXPR) &&
        quantum_heap_updates.count(strip(value)))
        return lower_heap_effect(strip(value));
    if (code == CALL_EXPR && (intrinsic(value) == "measure" || intrinsic(value) == "reset")) {
        tree lowered = lower_heap_channel(value);
        if (lowered)
            return lowered;
    }
    if (quantum_value_programs.count(value)) {
        tree list = alloc_stmt_list();
        tree locals = NULL_TREE;
        const auto &operation = quantum_value_programs.at(value);
        for (tree step : operation.prefix) {
            if (TREE_CODE(step) == DECL_EXPR) {
                tree decl = DECL_EXPR_DECL(step);
                DECL_CHAIN(decl) = locals;
                locals = decl;
                // These compiler-private captures start in |0> on every
                // branch. Allocate them unconditionally; only their value
                // computation belongs under the coherent controls.
                tree initial = strip(DECL_INITIAL(decl));
                if (!quantum(decl) || !initial || !integer_zerop(initial)) {
                    error_at(at(value), "|c>: private quantum captures require fresh zero storage");
                    return build_zero_cst(TREE_TYPE(value));
                }
                auto saved_controls = std::move(controls);
                controls.clear();
                if (dynamic_depth) {
                    auto &capture = variables.at(decl);
                    capture.lowered = capture.clean = capture.basis_known = true;
                    capture.optional_definition = true;
                    capture.runtime_history = true;
                    capture.lower = capture.upper = 0;
                    append(
                        &list,
                        emit_operation("{\"op\":\"qalloc\",\"id\":" + std::to_string(capture.id) +
                                           ",\"width\":" + std::to_string(capture.width) +
                                           ",\"signed\":" + (capture.is_signed ? "true" : "false") +
                                           ",\"ancilla\":true,\"name\":" + json(capture.name) + '}',
                                       at(value)));
                    append(
                        &list,
                        emit_operation("{\"op\":\"qprepare\",\"id\":" + std::to_string(capture.id) +
                                           ",\"lower\":0,\"upper\":0}",
                                       at(value)));
                } else
                    append(&list, lower_node(step));
                controls = std::move(saved_controls);
            } else {
                auto &capture = variables.at(strip(TREE_OPERAND(step, 0)));
                if (!capture.lowered || !capture.clean || capture.derived ||
                    dependent(capture.id)) {
                    error_at(at(value),
                             "|c>: private quantum capture requires independent clean storage");
                    return build_zero_cst(TREE_TYPE(value));
                }
                consume(capture);
                unsigned previous_depth = coherent_expression_depth;
                coherent_expression_depth += !cpu_library_saves.count(strip(TREE_OPERAND(step, 1)));
                std::set<unsigned> dependencies;
                std::string captured = cast_result(
                    evaluate_expression(TREE_OPERAND(step, 1), dependencies, &list), capture);
                coherent_expression_depth = previous_depth;
                captured =
                    select_controls(captured,
                                    "{\"op\":\"const\",\"bits\":" + std::to_string(capture.width) +
                                        ",\"signed\":false,\"value\":0}",
                                    capture.width,
                                    false,
                                    dependencies);
                capture.creation = captured;
                capture.dependencies = dependencies;
                capture.derived = true;
                capture.measured = capture.clean = capture.basis_known = capture.pristine_uniform =
                    false;
                capture.range_max =
                    capture.width == 64 ? UINT64_MAX : (uint64_t{1} << capture.width) - 1;
                append(&list,
                       emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(capture.id) +
                                          ",\"expr\":" + captured + '}',
                                      at(value)));
            }
            cleanup(&list);
        }
        for (tree update : operation.updates) {
            auto &target = variables.at(strip(TREE_OPERAND(update, 0)));
            cleanup(&list);
            if (!target.lowered || target.moved || target.released) {
                error_at(at(value), "|c>: string copy requires available destination storage");
                return build_zero_cst(TREE_TYPE(value));
            }
            consume(target);
            taint_uniform(target.id);
            for (const auto &control : controls)
                taint_uniform(control.first);
            // Missing-terminator leaves encode a circuit domain check, even
            // when this particular source supplies only captured CPU bytes.
            unsigned previous_depth = coherent_expression_depth;
            ++coherent_expression_depth;
            std::set<unsigned> dependencies;
            std::string expression = cast_result(
                evaluate_expression(TREE_OPERAND(update, 1), dependencies, &list), target);
            coherent_expression_depth = previous_depth;
            // A copy overwrites information. A self-dependent byte mask is
            // not a permutation of the old word; retain its previous owner.
            auto mask = operation.bit_masks.find(update);
            if (mask != operation.bit_masks.end())
                patched_assignment(target,
                                   expression,
                                   dependencies,
                                   mask->second,
                                   at(value),
                                   &list,
                                   operation.quantum_masks.count(update)
                                       ? operation.quantum_masks.at(update)
                                       : NULL_TREE);
            else
                versioned_assignment(target, expression, dependencies, at(value), &list);
            cleanup(&list);
        }
        tree result = build_zero_cst(TREE_TYPE(value));
        if (operation.result && !value_program_prefix) {
            std::set<unsigned> dependencies;
            evaluate_expression(operation.result, dependencies, &list);
            cleanup(&list);
        }
        if (locals)
            return build2(COMPOUND_EXPR,
                          TREE_TYPE(value),
                          build3(BIND_EXPR, void_type_node, locals, list, NULL_TREE),
                          result);
        for (auto it = tsi_last(list); !tsi_end_p(it); tsi_prev(&it))
            result = build2(COMPOUND_EXPR, TREE_TYPE(value), tsi_stmt(it), result);
        return result;
    }
    if (quantum_memory_sets.count(value)) {
        const auto &operation = quantum_memory_sets.at(value);
        tree list = alloc_stmt_list();
        for (const auto &entry : operation.elements) {
            const auto &target = variables.at(entry.first);
            if (!target.lowered || target.moved || target.released) {
                error_at(at(value), "|c>: quantum memset requires available checked storage");
                return build_zero_cst(TREE_TYPE(value));
            }
        }
        bool runtime_iteration = dynamic_depth > cpu_branches.size();
        unsigned fill_capture = UINT_MAX;
        cleanup(&list);
        if (operation.elements.empty() && !has_quantum(operation.fill) && controls.empty()) {
            // Even a zero-length C call evaluates its value argument once.
            append(&list, lower_node(operation.fill));
        } else {
            std::set<unsigned> fill_dependencies;
            std::string byte = evaluate_expression(operation.fill, fill_dependencies, &list);
            if (!operation.elements.empty())
                byte = select_controls(byte,
                                       "{\"op\":\"const\",\"bits\":8,\"signed\":false,\"value\":0}",
                                       8,
                                       false,
                                       fill_dependencies);
            if (operation.elements.empty())
                byte = select_controls(byte,
                                       "{\"op\":\"const\",\"bits\":8,\"signed\":false,\"value\":0}",
                                       8,
                                       false,
                                       fill_dependencies);
            std::set<unsigned> fill_parameters = active_cpu_parameters;
            bool aliases_fill = false;
            for (const auto &entry : operation.elements)
                aliases_fill |= fill_dependencies.count(variables.at(entry.first).id) != 0;
            bool inline_fill = false;
            if (!runtime_iteration && !runtime_memory_depth && controls.empty() &&
                operation.elements.size() == 1) {
                const auto &entry = operation.elements.front();
                unsigned width = variables.at(entry.first).width;
                uint64_t full = width == 64 ? UINT64_MAX : ((uint64_t{1} << width) - 1);
                // Expanding at most two byte copies bounds repeated synthesis.
                // Wider words keep one shared capture for their repeated byte.
                inline_fill = entry.second == full && width <= 16;
            }
            // A single unconditional whole-word patch evaluates its complete
            // byte expression into the patch workspace before the exchange.
            // It needs no extra shared byte capture; the checked patch still
            // transports old producer and borrower recipes across that exchange.
            if (aliases_fill && !inline_fill) {
                // Runtime assignments reuse public identities. Capture the
                // once-evaluated fill before the first word replaces an input.
                Variable capture{};
                capture.id = next_id++;
                capture.width = 8;
                capture.name = "__cket_memset_fill_" + std::to_string(capture.id);
                capture.decl = build_decl(at(value),
                                          VAR_DECL,
                                          get_identifier(capture.name.c_str()),
                                          unsigned_char_type_node);
                capture.lowered = capture.derived = capture.optional_definition = true;
                capture.range_max = 255;
                capture.dependencies = fill_dependencies;
                capture.creation = byte;
                variables.emplace(capture.decl, capture);
                remaining[capture.id] = 1;
                fill_capture = capture.id;
                active_cpu_parameters.clear();
                append(
                    &list,
                    emit_operation("{\"op\":\"qalloc\",\"id\":" + std::to_string(capture.id) +
                                       ",\"width\":8,\"signed\":false,\"ancilla\":true,\"name\":" +
                                       json(capture.name) + '}',
                                   at(value)));
                active_cpu_parameters = fill_parameters;
                append(&list,
                       emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(capture.id) +
                                          ",\"expr\":" + byte + '}',
                                      at(value)));
                byte = register_expression(capture);
                fill_dependencies = {capture.id};
                fill_parameters.clear();
            }
            if (operation.elements.empty()) {
                // Evaluate a quantum argument's definedness even for n=0,
                // then invert its private temporary without an observation.
                Variable temporary{};
                temporary.id = next_id++;
                temporary.width = 8;
                temporary.name = "__cket_memset_argument_" + std::to_string(temporary.id);
                temporary.decl = build_decl(at(value),
                                            VAR_DECL,
                                            get_identifier(temporary.name.c_str()),
                                            unsigned_char_type_node);
                temporary.lowered = temporary.derived = true;
                temporary.range_max = 255;
                temporary.dependencies = fill_dependencies;
                temporary.creation = byte;
                variables.emplace(temporary.decl, temporary);
                remaining[temporary.id] = 0;
                active_cpu_parameters.clear();
                append(&list,
                       emit_operation("{\"op\":\"qalloc\",\"id\":" + std::to_string(temporary.id) +
                                          ",\"width\":8,\"signed\":false,\"ancilla\":true}",
                                      at(value)));
                active_cpu_parameters = fill_parameters;
                append(&list,
                       emit_operation("{\"op\":\"qcompute\",\"id\":" +
                                          std::to_string(temporary.id) + ",\"expr\":" + byte + '}',
                                      at(value)));
                cleanup(&list);
            }
            for (const auto &entry : operation.elements) {
                auto &target = variables.at(entry.first);
                consume(target);
                // A pure read of this word's low byte written back to that
                // same byte is an identity. The once-evaluated fill capture
                // still supplies any later array elements in this call.
                if (entry.second == 255 && strip(operation.fill) == entry.first)
                    continue;
                taint_uniform(target.id);
                for (unsigned source : fill_dependencies)
                    taint_uniform(source);
                for (const auto &control : controls)
                    taint_uniform(control.first);
                bool reuse_basis = !runtime_iteration && (target.clean || target.basis_known) &&
                                   !target.derived && !dependent(target.id) &&
                                   !fill_dependencies.count(target.id);
                for (const auto &control : controls)
                    if (control.first == target.id)
                        reuse_basis = false;
                uint64_t full =
                    target.width == 64 ? UINT64_MAX : ((uint64_t{1} << target.width) - 1);
                std::string type =
                    ",\"bits\":" + std::to_string(target.width) + ",\"signed\":false";
                std::string widened = "{\"op\":\"cast\"" + type + ",\"args\":[" + byte + "]}";
                std::string pattern;
                for (unsigned shift = 0; shift < target.width; shift += 8) {
                    if (!(entry.second & (uint64_t{255} << shift)))
                        continue;
                    std::string part =
                        shift ? "{\"op\":\"shl\"" + type + ",\"args\":[" + widened +
                                    ",{\"op\":\"const\",\"bits\":32,\"signed\":false,\"value\":" +
                                    std::to_string(shift) + "}]}"
                              : widened;
                    pattern = pattern.empty() ? part
                                              : "{\"op\":\"bor\"" + type + ",\"args\":[" + pattern +
                                                    ',' + part + "]}";
                }
                std::set<unsigned> dependencies = fill_dependencies;
                if (entry.second != full || aliases_fill) {
                    std::string previous;
                    if (reuse_basis)
                        previous = "{\"op\":\"const\"" + type + ",\"value\":" +
                                   std::to_string(target.basis_known ? target.lower : 0) + '}';
                    else {
                        dependencies.insert(target.id);
                        previous = "{\"op\":\"cast\"" + type + ",\"args\":[" +
                                   register_expression(target) + "]}";
                    }
                    std::string kept = "{\"op\":\"band\"" + type + ",\"args\":[" + previous +
                                       ",{\"op\":\"const\"" + type +
                                       ",\"value\":" + std::to_string(full ^ entry.second) + "}]}";
                    pattern =
                        "{\"op\":\"bor\"" + type + ",\"args\":[" + kept + ',' + pattern + "]}";
                    if (!reuse_basis) {
                        active_cpu_parameters = fill_parameters;
                        patched_assignment(
                            target,
                            cast_result(pattern, target),
                            dependencies,
                            build_int_cstu(long_long_unsigned_type_node, entry.second),
                            at(value),
                            &list);
                        continue;
                    }
                }
                if (reuse_basis && !observed_quantum_outputs.count(target.decl)) {
                    active_cpu_parameters = fill_parameters;
                    compute_known_storage(
                        target, cast_result(pattern, target), dependencies, at(value), &list);
                    continue;
                }
                if (reuse_basis) {
                    active_cpu_parameters.clear();
                    if (target.basis_known && target.lower)
                        append(&list,
                               emit_operation(
                                   "{\"op\":\"qxor_inplace\",\"id\":" + std::to_string(target.id) +
                                       ",\"value\":" + std::to_string(target.lower) +
                                       control_json() + '}',
                                   at(value)));
                    active_cpu_parameters = fill_parameters;
                    append(&list,
                           emit_operation("{\"op\":\"qxor_inplace\",\"id\":" +
                                              std::to_string(target.id) + ",\"expr\":" +
                                              cast_result(pattern, target) + control_json() + '}',
                                          at(value)));
                    target.range_max = full;
                    target.measured = target.clean = target.basis_known = false;
                    ++target.epoch;
                    continue;
                }
                active_cpu_parameters = fill_parameters;
                versioned_assignment(
                    target, cast_result(pattern, target), dependencies, at(value), &list);
            }
            if (fill_capture != UINT_MAX)
                remaining[fill_capture] = 0;
        }
        // Local destination borrows have already been resolved by the frontend.
        // Unsupported general CPU consumers still reject this marker.
        tree result = build_zero_cst(TREE_TYPE(value));
        for (auto it = tsi_last(list); !tsi_end_p(it); tsi_prev(&it))
            result = build2(COMPOUND_EXPR, TREE_TYPE(value), tsi_stmt(it), result);
        return result;
    }
    if (quantum_memory_copies.count(value)) {
        const auto &operation = quantum_memory_copies.at(value);
        tree list = alloc_stmt_list();
        // Check every precondition before mutating metadata or emitting a write.
        for (const auto &pair : operation.elements) {
            auto &target = variables.at(pair.first), &source = variables.at(pair.second);
            if (!target.lowered || target.moved || target.released || !source.lowered ||
                source.moved || source.released) {
                error_at(at(value), "|c>: quantum memory copy requires available checked storage");
                return build_zero_cst(TREE_TYPE(value));
            }
            if (pair.first == pair.second)
                continue; // Exact memmove aliases preserve arbitrary states.
            for (const auto &control : controls)
                if (target.id == control.first) {
                    error_at(at(value), "|c>: quantum memory copy destination aliases its control");
                    return build_zero_cst(TREE_TYPE(value));
                }
        }
        for (const auto &pair : operation.elements) {
            auto &target = variables.at(pair.first), &source = variables.at(pair.second);
            consume(target);
            if (pair.first == pair.second) {
                consume(source);
                continue;
            }
            std::set<unsigned> dependencies;
            std::string expr = cast_result(expression(pair.second, dependencies), target);
            if (dynamic_depth > cpu_branches.size() || (!target.clean && !target.basis_known) ||
                target.derived || dependent(target.id)) {
                taint_uniform(source.id);
                versioned_assignment(target, expr, dependencies, at(value), &list);
                continue;
            }
            if (target.basis_known && target.lower)
                append(&list,
                       emit_operation(
                           "{\"op\":\"qxor_inplace\",\"id\":" + std::to_string(target.id) +
                               ",\"value\":" + std::to_string(target.lower) + control_json() + '}',
                           at(value)));
            append(&list,
                   emit_operation("{\"op\":\"qxor_inplace\",\"id\":" + std::to_string(target.id) +
                                      ",\"expr\":" + expr + control_json() + '}',
                                  at(value)));
            taint_uniform(source.id);
            taint_uniform(target.id);
            target.range_max =
                target.width == 64 ? UINT64_MAX : ((uint64_t{1} << target.width) - 1);
            ++target.epoch;
            target.measured = target.clean = target.basis_known = false;
        }
        if (!operation.elements.empty())
            for (const auto &control : controls)
                taint_uniform(control.first);
        // The C return pointer is currently accepted only when discarded. CPU
        // contexts detect this marker as quantum before attempting this lowering.
        tree result = build_zero_cst(TREE_TYPE(value));
        for (auto it = tsi_last(list); !tsi_end_p(it); tsi_prev(&it))
            result = build2(COMPOUND_EXPR, TREE_TYPE(value), tsi_stmt(it), result);
        return result;
    }
    if (CONVERT_EXPR_P(value) && TREE_TYPE(value) == void_type_node &&
        (quantum_memory_copies.count(strip(value)) || quantum_memory_sets.count(strip(value)) ||
         quantum_value_programs.count(strip(value))))
        return lower_node(strip(value));
    // GCC can retain an integer conversion around a discarded postfix value.
    // Value consumers serialize that conversion in expression(); a statement
    // still needs the enclosed effects and must release its unused result.
    if ((CONVERT_EXPR_P(value) || code == NON_LVALUE_EXPR) && INTEGRAL_TYPE_P(TREE_TYPE(value)) &&
        TYPE_PRECISION(TREE_TYPE(value)) <= 64 && quantum_value_programs.count(strip(value)) &&
        quantum_value_programs.at(strip(value)).result)
        return lower_node(strip(value));
    if ((code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
         code == POSTDECREMENT_EXPR) &&
        selected_storage(TREE_OPERAND(value, 0))) {
        tree selection = selected_storage(TREE_OPERAND(value, 0));
        tree type = TREE_TYPE(quantum_indexed_accesses.at(selection).elements.front());
        if (!TYPE_UNSIGNED(type) || TYPE_PRECISION(type) == 1) {
            error_at(at(value),
                     "|c>: indexed increment currently requires an unsigned integer register");
            return constant(0);
        }
        return lower_indexed_operation(
            selection,
            "qadd_inplace",
            build_int_cst(long_long_integer_type_node,
                          code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR ? -1 : 1),
            false,
            at(value));
    }
    if (code == MODIFY_EXPR && selected_storage(TREE_OPERAND(value, 0))) {
        tree selection = selected_storage(TREE_OPERAND(value, 0)),
             rhs = strip(TREE_OPERAND(value, 1));
        auto operation = TREE_CODE(rhs);
        tree type = TREE_TYPE(quantum_indexed_accesses.at(selection).elements.front());
        tree operand = indexed_delta(
            TREE_OPERAND(value, 1), selection, TYPE_PRECISION(type), operation == BIT_XOR_EXPR);
        if (!operand || has_quantum(operand) || !TYPE_UNSIGNED(type) || TYPE_PRECISION(type) == 1) {
            error_at(
                at(value),
                "|c>: indexed update currently supports unsigned addition, subtraction or XOR with a classical operand");
            return constant(0);
        }
        return lower_indexed_operation(selection,
                                       operation == BIT_XOR_EXPR ? "qxor_inplace" : "qadd_inplace",
                                       operand,
                                       false,
                                       at(value));
    }
    if (code == CALL_EXPR) {
        std::string kind = intrinsic(value);
        if ((kind == "measure" || kind == "reset" || kind == "fourier" ||
             kind == "inverse_fourier") &&
            selected_storage(CALL_EXPR_ARG(value, 0)) &&
            (kind != "measure" || measurement_storage(CALL_EXPR_ARG(value, 0), TREE_TYPE(value))))
            return fold_convert(TREE_TYPE(value),
                                lower_indexed_operation(selected_storage(CALL_EXPR_ARG(value, 0)),
                                                        kind == "measure" ? "qmeasure"
                                                        : kind == "reset" ? "qreset"
                                                                          : "qfourier",
                                                        NULL_TREE,
                                                        kind == "inverse_fourier",
                                                        at(value)));
        if (quantum_indexed_accesses.count(value)) {
            error_at(
                at(value),
                "|c>: indexed quantum storage cannot be implicitly read or moved; use an implemented indexed operation or explicit measure");
            return constant(0);
        }
    }
    if (CONVERT_EXPR_P(value) || code == NON_LVALUE_EXPR) {
        tree inner = strip(value);
        auto kind = TREE_CODE(inner);
        if ((kind == PREINCREMENT_EXPR || kind == POSTINCREMENT_EXPR || kind == PREDECREMENT_EXPR ||
             kind == POSTDECREMENT_EXPR) &&
            (quantum(strip(TREE_OPERAND(inner, 0))) || selected_storage(TREE_OPERAND(inner, 0))))
            return lower_node(inner);
    }
    if (code == BIND_EXPR) {
        BIND_EXPR_BODY(value) = lower_node(BIND_EXPR_BODY(value));
        if (!controls.empty()) {
            tree tail = alloc_stmt_list();
            for (tree v = BIND_EXPR_VARS(value); v; v = DECL_CHAIN(v)) {
                auto found = variables.find(v);
                if (found == variables.end())
                    continue;
                auto &var = found->second;
                if (!var.lowered || var.released || var.moved || var.measured)
                    continue;
                if (var.derived && !var.optional_definition && !dependent(var.id)) {
                    std::string inv =
                        var.creation.empty() ||
                                var.creation.find("\"op\":\"parameter\"") != std::string::npos
                            ? "{\"op\":\"quncompute\",\"id\":" + std::to_string(var.id) +
                                  ",\"saved\":true" + control_json() + '}'
                            : "{\"op\":\"quncompute\",\"id\":" + std::to_string(var.id) +
                                  ",\"expr\":" + var.creation + control_json() + '}';
                    append(&tail, emit_operation(inv, at(v)));
                    append(&tail,
                           emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(var.id) +
                                              '}',
                                          at(v)));
                    var.released = true;
                } else if (var.optional_definition && !dependent(var.id)) {
                    append(&tail,
                           emit_operation("{\"op\":\"qdispose\",\"id\":" + std::to_string(var.id) +
                                              '}',
                                          at(v)));
                    var.released = true;
                }
            }
            if (TREE_CODE(tail) == STATEMENT_LIST && !tsi_end_p(tsi_start(tail))) {
                tree combined = alloc_stmt_list();
                append(&combined, BIND_EXPR_BODY(value));
                append(&combined, tail);
                BIND_EXPR_BODY(value) = combined;
            }
        }
        return value;
    }
    if (code == STATEMENT_LIST) {
        tree result = alloc_stmt_list();
        for (auto it = tsi_start(value); !tsi_end_p(it); tsi_next(&it)) {
            append(&result, lower_node(tsi_stmt(it)));
            cleanup(&result);
        }
        return result;
    }
    if (code == COMPOUND_EXPR) {
        tree update = strip(TREE_OPERAND(value, 1));
        tree saved_operand = TREE_OPERAND(value, 0);
        if (TREE_CODE(saved_operand) == SAVE_EXPR && has_quantum(saved_operand) &&
            TREE_CODE(update) == MODIFY_EXPR && quantum(strip(TREE_OPERAND(update, 0))) &&
            references_storage(update, saved_operand)) {
            // GCC sequences a shared compound-assignment operand before its
            // update. Capture a quantum effect once and pin it until consumed.
            tree list = alloc_stmt_list();
            ExpressionFrame frame{&list, {}};
            expression_frames.push_back(&frame);
            std::set<unsigned> deps;
            expression(saved_operand, deps);
            append(&list, lower_node(update));
            expression_frames.pop_back();
            return list;
        }
        if (TREE_CODE(update) == MODIFY_EXPR &&
            (quantum(strip(TREE_OPERAND(update, 0))) ||
             selected_storage(TREE_OPERAND(update, 0))) &&
            !has_quantum(TREE_OPERAND(value, 0))) {
            // UBSan can mark a shared pure arithmetic SAVE_EXPR as effectful.
            // Its actual consumer must serialize it inside the controlled
            // expression. Only skip the duplicate prefix when that same
            // SAVE_EXPR occurs in the update; an unrelated comma operand
            // still has its own evaluation and definedness obligations.
            tree prefix = TREE_OPERAND(value, 0);
            if (!controls.empty() && TREE_CODE(prefix) == SAVE_EXPR &&
                quantum_pure_expression(prefix) && references_storage(update, prefix))
                return lower_node(update);
            // GCC saves a side-effecting compound-assignment operand before
            // updating the destination. Keep its shared SAVE_EXPR intact so
            // native C evaluates the operand exactly once.
            if (!controls.empty() && TREE_SIDE_EFFECTS(TREE_OPERAND(value, 0))) {
                error_at(
                    at(value),
                    "|c>: a classical side effect in an arithmetic operand cannot execute inside coherent quantum control");
                return value;
            }
            tree list = alloc_stmt_list();
            append(&list, lower_node(TREE_OPERAND(value, 0)));
            append(&list, lower_node(update));
            return list;
        }
    }
    if (code == DECL_EXPR) {
        tree decl = DECL_EXPR_DECL(value);
        if (variables.count(decl))
            return lower_quantum_decl(variables.at(decl));
        if (!controls.empty() && !procedure_cpu_flags.count(decl) &&
            !coherent_cpu_locals.count(decl))
            error_at(at(decl),
                     "|c>: classical storage cannot be created coherently inside a quantum if");
        if (DECL_INITIAL(decl) && has_quantum(DECL_INITIAL(decl))) {
            error_at(
                at(decl),
                "|c>: classical initialization cannot read a quantum value; measure explicitly");
            return value;
        }
        if (DECL_INITIAL(decl))
            DECL_INITIAL(decl) = coherent_cpu_locals.count(decl)
                                     ? guarded_cpu_binding(DECL_INITIAL(decl), at(decl), true, true)
                                     : lower_node(DECL_INITIAL(decl));
        return value;
    }
    if (code == RETURN_EXPR) {
        if (has_quantum(TREE_OPERAND(value, 0))) {
            error_at(at(value),
                     "|c>: returning a quantum value through the CPU requires explicit measure");
            return value;
        }
        bool live = false;
        for (const auto &entry : variables)
            live |= entry.second.lowered && !entry.second.measured && !entry.second.released &&
                    !entry.second.moved;
        if (!controls.empty() || (live && dynamic_depth))
            error_at(at(value), "|c>: return inside a quantum region needs proven cleanup");
        if (TREE_OPERAND(value, 0))
            TREE_OPERAND(value, 0) = lower_node(TREE_OPERAND(value, 0));
        // Ordinary C functions have no register cleanup to emit. Preserve GCC's
        // return assignment so inlining and SSA retain the actual return value.
        if (variables.empty())
            return value;
        tree list = alloc_stmt_list();
        // The return expression may perform explicit measurement. Evaluate it
        // before emitting release calls, preserving actual native/IR order.
        tree operand = TREE_OPERAND(value, 0);
        if (operand && TREE_TYPE(operand) != void_type_node) {
            tree result = DECL_RESULT(active_function);
            if (TREE_CODE(operand) == MODIFY_EXPR && TREE_OPERAND(operand, 0) == result)
                append(&list, operand);
            else
                append(&list, build2(MODIFY_EXPR, TREE_TYPE(result), result, operand));
            TREE_OPERAND(value, 0) = result;
        }
        cleanup(&list);
        append(&list, value);
        if (!dynamic_depth)
            saw_return = true;
        return list;
    }
    // A pure CPU predicate inside a coherent region is a circuit input.
    // Lower its typed arithmetic under the existing quantum controls, keeping
    // inactive division/shift domains lazy instead of executing them on CPU.
    bool checked_cpu_branch = quantum_memory_cpu_branches.count(value) ||
                              procedure_cpu_branches.count(value) ||
                              coherent_cpu_branches.count(value);
    bool coherent_cpu_condition = code == COND_EXPR && TREE_TYPE(value) == void_type_node &&
                                  !checked_cpu_branch && !controls.empty() &&
                                  quantum_pure_expression(TREE_OPERAND(value, 0));
    if (code == COND_EXPR && TREE_TYPE(value) == void_type_node &&
        (has_quantum(TREE_OPERAND(value, 0)) || coherent_cpu_condition)) {
        tree list = alloc_stmt_list();
        std::set<unsigned> deps;
        bool nested = !controls.empty();
        coherent_expression_depth += nested;
        std::string predicate = "{\"op\":\"cast\",\"bits\":1,\"signed\":false,\"args\":[" +
                                evaluate_expression(TREE_OPERAND(value, 0), deps, &list) + "]}";
        coherent_expression_depth -= nested;
        predicate = select_controls(predicate,
                                    "{\"op\":\"const\",\"bits\":1,\"signed\":false,\"value\":0}",
                                    1,
                                    false,
                                    deps);
        unsigned flag = next_id++;
        std::set<unsigned> parameters;
        parameters.swap(active_cpu_parameters);
        append(&list,
               emit_cpu_storage("{\"op\":\"qalloc\",\"id\":" + std::to_string(flag) +
                                    ",\"width\":1,\"signed\":false,\"ancilla\":true}",
                                at(value),
                                flag,
                                true));
        active_cpu_parameters.swap(parameters);
        append(&list,
               emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(flag) +
                                  ",\"expr\":" + predicate + '}',
                              at(value)));
        // A live predicate's sources cannot be changed before its inverse.
        Variable guard{};
        guard.id = flag;
        guard.width = 1;
        guard.range_max = 1;
        guard.lowered = guard.derived = true;
        guard.optional_definition = !cpu_branches.empty();
        guard.dependencies = deps;
        guard.creation = predicate;
        tree key =
            build_decl(at(value), VAR_DECL, get_identifier("__cket_guard"), boolean_type_node);
        guard.decl = key;
        variables.emplace(key, guard);
        controls.push_back({flag, 1});
        append(&list, lower_node(TREE_OPERAND(value, 1)));
        controls.back().second = 0;
        append(&list, lower_node(TREE_OPERAND(value, 2)));
        controls.pop_back();
        if (dependent(flag) || !variables.at(key).derived) {
            variables.at(key).history = true;
            append(&list,
                   emit_cpu_storage("{\"op\":\"qretain\",\"id\":" + std::to_string(flag) + '}',
                                    at(value),
                                    flag,
                                    false));
        } else {
            bool optional = variables.at(key).optional_definition;
            variables.erase(key);
            if (optional)
                append(&list,
                       emit_operation("{\"op\":\"qdispose\",\"id\":" + std::to_string(flag) + '}',
                                      at(value)));
            else {
                append(&list, emit_operation(inverse_operation(flag, predicate), at(value)));
                append(&list,
                       emit_operation("{\"op\":\"qrelease\",\"id\":" + std::to_string(flag) + '}',
                                      at(value)));
            }
        }
        return list;
    }
    if (code == COND_EXPR && TREE_TYPE(value) == void_type_node) {
        // GCC's C frontend injects scalar UBSan divrem/shift guards as void
        // COND_EXPR nodes before PRE_GENERICIZE. Keep the runtime check intact
        // on CPU without emitting empty dynamic CPU control markers in the IR.
        if (gcc_quantum_sanitizer_guard(value) && controls.empty()) {
            TREE_OPERAND(value, 0) = lower_node(TREE_OPERAND(value, 0));
            TREE_OPERAND(value, 1) = lower_node(TREE_OPERAND(value, 1));
            return value;
        }
        if (!controls.empty() && !checked_cpu_branch) {
            error_at(at(value),
                     "|c>: classical branch inside quantum control is not supported yet");
            return value;
        }
        tree condition = TREE_OPERAND(value, 0);
        if ((procedure_cpu_branches.count(value) || coherent_cpu_branches.count(value)) &&
            !controls.empty()) {
            if (!pure_cpu_capture(condition)) {
                error_at(at(value), "|c>: a private CPU branch requires a pure CPU predicate");
                return value;
            }
            condition = guarded_cpu_binding(condition, at(value), false, true);
        } else
            condition = lower_node(condition);
        tree choice = save_expr(fold_convert(boolean_type_node, condition));
        TREE_OPERAND(value, 0) = choice;
        // A CPU branch does not itself change quantum storage. Each arm starts
        // with the incoming certificates; writes invalidate their own values
        // and the join intersects the two results. Dropping a known constant
        // here would unnecessarily turn a cleanable fill into retained history.
        auto incoming = variables;
        auto before = remaining;
        auto then_uses = branch_uses(TREE_OPERAND(value, 1));
        auto else_uses = branch_uses(TREE_OPERAND(value, 2));
        auto after = before;
        for (auto &entry : after) {
            unsigned branch = then_uses[entry.first] + else_uses[entry.first];
            entry.second = entry.second > branch ? entry.second - branch : 0;
        }
        size_t position = instructions.size();
        CpuBranch region;
        for (const auto &entry : incoming)
            if (entry.second.lowered && !entry.second.released && !entry.second.moved)
                region.incoming.insert(entry.second.id);
        cpu_branches.push_back(&region);
        // Record dynamic CPU control explicitly, never flatten it for export.
        instructions.push_back("{\"op\":\"ccontrol_begin\"}");
        ++dynamic_depth;
        remaining = after;
        for (const auto &entry : then_uses)
            remaining[entry.first] += entry.second;
        TREE_OPERAND(value, 1) = lower_node(TREE_OPERAND(value, 1));
        auto then_state = variables;
        variables = incoming;
        remaining = after;
        for (const auto &entry : else_uses)
            remaining[entry.first] += entry.second;
        instructions.push_back("{\"op\":\"ccontrol_else\"}");
        TREE_OPERAND(value, 2) = lower_node(TREE_OPERAND(value, 2));
        auto else_state = variables;
        instructions.push_back("{\"op\":\"ccontrol_end\"}");
        tree join = alloc_stmt_list();
        merge_cpu_versions(incoming, then_state, else_state, after, choice, at(value), &join);
        --dynamic_depth;
        cpu_branches.pop_back();
        tree result = alloc_stmt_list();
        if (cpu_branches.empty()) {
            // Evaluate the source condition before any storage operations and
            // keep its value for joins even if an arm mutates its CPU inputs.
            append(&result, choice);
            for (tree call : region.prefix)
                append(&result, call);
            instructions.insert(instructions.begin() + position,
                                region.operations.begin(),
                                region.operations.end());
        }
        append(&result, value);
        append(&result, join);
        if (cpu_branches.empty()) {
            for (unsigned id : region.allocations) {
                bool represented = false;
                for (const auto &entry : variables)
                    represented |=
                        entry.second.id == id && !entry.second.released && !entry.second.moved;
                if (!represented)
                    append(&result,
                           emit_operation("{\"op\":\"qdispose\",\"id\":" + std::to_string(id) + '}',
                                          at(value)));
            }
            cleanup(&result);
        }
        return result;
    }
    if (code == WHILE_STMT || code == DO_STMT || code == FOR_STMT || code == LOOP_EXPR) {
        tree condition = code == WHILE_STMT ? WHILE_COND(value)
                         : code == DO_STMT  ? DO_COND(value)
                         : code == FOR_STMT ? FOR_COND(value)
                                            : TREE_OPERAND(value, 0);
        bool coherent_loop = !controls.empty() && coherent_cpu_loops.count(value);
        if (has_quantum(condition) || (!controls.empty() && !coherent_loop)) {
            error_at(
                at(value),
                "|c>: quantum while/for requires a proven finite reversible iteration bound; no implicit measurement is allowed");
            return value;
        }
        invalidate_cpu_ranges();
        auto incoming = variables;
        instructions.push_back("{\"op\":\"cloop_begin\"}");
        ++dynamic_depth;
        auto loop_condition = [coherent_loop, value](tree condition) {
            return coherent_loop
                       ? guarded_cpu_binding(
                             condition ? condition : boolean_true_node, at(value), false, true)
                       : lower_node(condition);
        };
        if (code == WHILE_STMT) {
            WHILE_COND(value) = loop_condition(WHILE_COND(value));
            WHILE_BODY(value) = lower_node(WHILE_BODY(value));
        } else if (code == DO_STMT) {
            DO_COND(value) = loop_condition(DO_COND(value));
            DO_BODY(value) = lower_node(DO_BODY(value));
        } else if (code == FOR_STMT) {
            FOR_INIT_STMT(value) = lower_node(FOR_INIT_STMT(value));
            FOR_COND(value) = loop_condition(FOR_COND(value));
            FOR_BODY(value) = lower_node(FOR_BODY(value));
            FOR_EXPR(value) = lower_node(FOR_EXPR(value));
        } else
            TREE_OPERAND(value, 0) = lower_node(TREE_OPERAND(value, 0));
        auto back_edge = variables;
        merge_cpu_paths(incoming, back_edge, at(value));
        --dynamic_depth;
        instructions.push_back("{\"op\":\"cloop_end\"}");
        tree result = alloc_stmt_list();
        append(&result, value);
        for (const auto &entry : back_edge) {
            auto previous = incoming.find(entry.first);
            bool created = previous == incoming.end() ||
                           (entry.second.private_capture && !previous->second.lowered);
            if (created && entry.second.lowered && !entry.second.released && !entry.second.moved) {
                append(&result,
                       emit_operation(
                           "{\"op\":\"qdispose\",\"id\":" + std::to_string(entry.second.id) + '}',
                           at(value)));
                auto current = variables.find(entry.first);
                if (current != variables.end())
                    current->second.released = true;
            }
        }
        return result;
    }
    if ((code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR || code == PREDECREMENT_EXPR ||
         code == POSTDECREMENT_EXPR) &&
        quantum(strip(TREE_OPERAND(value, 0)))) {
        auto &var = variables.at(strip(TREE_OPERAND(value, 0)));
        // This statement synthesizes two references from one source reference.
        ++remaining[var.id];
        bool subtract = code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR;
        tree promoted =
            var.is_float ? TYPE_MAIN_VARIANT(TREE_TYPE(var.decl))
                         : (TYPE_PRECISION(TREE_TYPE(var.decl)) < TYPE_PRECISION(integer_type_node)
                                ? integer_type_node
                                : TYPE_MAIN_VARIANT(TREE_TYPE(var.decl)));
        tree one_cst = var.is_float ? build_real(promoted, dconst1) : build_int_cst(promoted, 1);
        tree rhs = build2(
            subtract ? MINUS_EXPR : PLUS_EXPR, promoted, fold_convert(promoted, var.decl), one_cst);
        tree assignment = build2(
            MODIFY_EXPR, TREE_TYPE(var.decl), var.decl, fold_convert(TREE_TYPE(var.decl), rhs));
        protected_set_expr_location(assignment, at(value));
        return lower_node(assignment);
    }
    if ((code == MODIFY_EXPR || code == INIT_EXPR) && quantum(strip(TREE_OPERAND(value, 0)))) {
        auto &var = variables.at(strip(TREE_OPERAND(value, 0)));
        tree rhs = TREE_OPERAND(value, 1);
        tree list = alloc_stmt_list();
        cleanup(&list);
        consume(var);
        if (var.moved || var.released) {
            error_at(
                at(value),
                "|c>: modifying this register would prevent uncomputation of a live dependent quantum value");
            return list;
        }
        taint_uniform(var.id);
        for (const auto &control : controls)
            taint_uniform(control.first);
        if (dependent(var.id) || var.derived ||
            (lossy_assignment(rhs, var.width) &&
             (!var.clean || references_storage(rhs, var.decl)))) {
            std::set<unsigned> deps;
            std::string expr = cast_result(evaluate_expression(rhs, deps, &list), var);
            versioned_assignment(var, expr, deps, at(value), &list);
            return list;
        }
        tree simple = strip(rhs);
        tree addend = NULL_TREE;
        if (TREE_CODE(simple) == PLUS_EXPR || TREE_CODE(simple) == MINUS_EXPR) {
            if (strip(TREE_OPERAND(simple, 0)) == var.decl)
                addend = TREE_OPERAND(simple, 1);
            else if (TREE_CODE(simple) == PLUS_EXPR && strip(TREE_OPERAND(simple, 1)) == var.decl)
                addend = TREE_OPERAND(simple, 0);
        }
        tree xor_operand = NULL_TREE;
        if (TREE_CODE(simple) == BIT_XOR_EXPR && var.width > 1) {
            if (strip(TREE_OPERAND(simple, 0)) == var.decl)
                xor_operand = TREE_OPERAND(simple, 1);
            else if (strip(TREE_OPERAND(simple, 1)) == var.decl)
                xor_operand = TREE_OPERAND(simple, 0);
        }
        if (xor_operand) {
            consume(var);
            bool lazy_cpu_operand = !controls.empty() && quantum_pure_expression(xor_operand) &&
                                    TREE_CODE(strip(xor_operand)) != INTEGER_CST &&
                                    !pure_cpu_scalar_read(xor_operand);
            if (has_quantum(xor_operand) || lazy_cpu_operand) {
                std::set<unsigned> deps;
                std::string expr = cast_result(evaluate_expression(xor_operand, deps, &list), var);
                expr = select_controls(expr,
                                       "{\"op\":\"const\",\"bits\":" + std::to_string(var.width) +
                                           ",\"signed\":false,\"value\":0}",
                                       var.width,
                                       var.is_signed,
                                       deps);
                if (deps.count(var.id)) {
                    error_at(at(value),
                             "|c>: XOR operand cannot depend on the overwritten register");
                    return list;
                }
                for (unsigned source : deps)
                    taint_uniform(source);
                append(&list,
                       emit_operation("{\"op\":\"qxor_inplace\",\"id\":" + std::to_string(var.id) +
                                          ",\"expr\":" + expr + control_json() + '}',
                                      at(value)));
            } else {
                if (!controls.empty() && TREE_SIDE_EFFECTS(xor_operand)) {
                    error_at(at(value),
                             "|c>: CPU effects in XOR cannot execute under coherent control");
                    return list;
                }
                tree operand = lower_node(xor_operand);
                if (TREE_CODE(strip(operand)) == INTEGER_CST)
                    append(&list,
                           emit_operation("{\"op\":\"qxor_inplace\",\"id\":" +
                                              std::to_string(var.id) + ",\"value\":" +
                                              std::to_string(static_cast<int64_t>(
                                                  TREE_INT_CST_LOW(strip(operand)))) +
                                              control_json() + '}',
                                          at(value)));
                else
                    append(
                        &list,
                        emit_operation("{\"op\":\"qxor_inplace\",\"id\":" + std::to_string(var.id) +
                                           ",\"dynamic\":true" + control_json() + '}',
                                       at(value),
                                       operand));
            }
        } else if (addend && has_quantum(addend) &&
                   (quantum_pure_expression(addend) || expression_saves.count(strip(addend))) &&
                   !references_storage(addend, var.decl) && !var.is_float && !var.is_signed &&
                   var.width > 1) {
            std::map<tree, tree> promoted;
            tree input = narrowed_integer_arithmetic(simple)
                             ? before_integer_narrowing(addend, TREE_TYPE(simple))
                             : addend;
            input = restore_integer_arithmetic(input, promoted);
            tree promoted_rhs = restore_integer_arithmetic(rhs, promoted);
            std::set<unsigned> deps;
            std::string raw = evaluate_expression(input, deps, &list);
            std::string operand =
                select_controls(cast_result(raw, var),
                                "{\"op\":\"const\",\"bits\":" + std::to_string(var.width) +
                                    ",\"signed\":false,\"value\":0}",
                                var.width,
                                false,
                                deps);
            if (deps.count(var.id)) {
                error_at(
                    at(value),
                    "|c>: modular expression addition requires a source independent of its destination");
                return list;
            }
            // Check the complete C operation, including signed promotions,
            // before modular lowering. Reuse the serialized operand so its
            // reads and captured CPU index are evaluated and consumed once.
            tree saved = build1(SAVE_EXPR, TREE_TYPE(input), input);
            expression_saves.emplace(saved, SavedExpression{raw, deps, active_cpu_parameters});
            std::map<tree, tree> bindings{{input, saved}};
            tree checked_rhs = clone_quantum_tree(promoted_rhs, bindings);
            std::set<unsigned> checked_deps;
            std::string checked = select_controls(
                cast_result(evaluate_expression(checked_rhs, checked_deps, &list), var),
                "{\"op\":\"const\",\"bits\":" + std::to_string(var.width) +
                    ",\"signed\":false,\"value\":0}",
                var.width,
                false,
                checked_deps);
            for (unsigned source : deps)
                taint_uniform(source);
            append(&list,
                   emit_operation(
                       "{\"op\":\"qadd_expression\",\"id\":" + std::to_string(var.id) +
                           ",\"expr\":" + operand + ",\"checked\":" + checked +
                           ",\"subtract\":" + (TREE_CODE(simple) == MINUS_EXPR ? "true" : "false") +
                           control_json() + '}',
                       at(value)));
        } else if (addend && !has_quantum(addend) && !var.is_float && !var.is_signed &&
                   var.width > 1 &&
                   (controls.empty() || TREE_CODE(strip(addend)) == INTEGER_CST ||
                    pure_cpu_scalar_read(addend) || !quantum_pure_expression(addend))) {
            if (!controls.empty() && TREE_SIDE_EFFECTS(addend)) {
                error_at(
                    at(value),
                    "|c>: a classical side effect in an arithmetic operand cannot execute inside coherent quantum control");
                return list;
            }
            consume(var);
            tree argument = addend;
            if (TREE_CODE(simple) == MINUS_EXPR)
                argument = fold_build1(NEGATE_EXPR, TREE_TYPE(argument), argument);
            argument = lower_node(argument);
            if (TREE_CODE(strip(argument)) == INTEGER_CST)
                append(&list,
                       emit_operation("{\"op\":\"qadd_inplace\",\"id\":" + std::to_string(var.id) +
                                          ",\"value\":" +
                                          std::to_string(static_cast<int64_t>(
                                              TREE_INT_CST_LOW(strip(argument)))) +
                                          control_json() + '}',
                                      at(value)));
            else
                append(&list,
                       emit_operation("{\"op\":\"qadd_inplace\",\"id\":" + std::to_string(var.id) +
                                          ",\"dynamic\":true" + control_json() + '}',
                                      at(value),
                                      argument));
        } else {
            std::set<unsigned> deps;
            std::string expr = cast_result(evaluate_expression(rhs, deps, &list), var);
            if (var.clean && !var.derived && !deps.count(var.id) && controls.empty() &&
                !dynamic_depth) {
                var.derived = true;
                var.dependencies = deps;
                var.creation = expr;
                var.measured = var.clean = var.basis_known = false;
                var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
                append(&list,
                       emit_operation("{\"op\":\"qcompute\",\"id\":" + std::to_string(var.id) +
                                          ",\"expr\":" + expr + '}',
                                      at(value)));
                return list;
            }
            // A controlled typed fallback retains its selected-domain proof
            // in the saved definition; gate controls alone do not guard it.
            if (deps != std::set<unsigned>{var.id} ||
                (!controls.empty() && deferred_cpu_operand(rhs))) {
                versioned_assignment(var, expr, deps, at(value), &list);
                return list;
            }
            append(&list,
                   emit_operation("{\"op\":\"qinplace\",\"id\":" + std::to_string(var.id) +
                                      ",\"expr\":" + expr + control_json() + '}',
                                  at(value)));
        }
        var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
        ++var.epoch;
        var.measured = var.clean = var.basis_known = false;
        return list;
    }
    if (code == CALL_EXPR) {
        auto kind = intrinsic(value);
        if (kind.compare(0, 6, "ctype:") == 0 && !has_quantum(value))
            kind.clear(); // The header's assembler alias calls ordinary libc.
        if (kind == "circuit" || kind == "inverse_circuit") {
            tree filename = strip(CALL_EXPR_ARG(value, 0));
            if (TREE_CODE(filename) == ADDR_EXPR)
                filename = TREE_OPERAND(filename, 0);
            if (TREE_CODE(filename) != STRING_CST) {
                error_at(at(value), "|c>: circuit module path must be a string literal");
                return constant(0);
            }
            std::string path = TREE_STRING_POINTER(filename);
            if (path.empty()) {
                error_at(at(value), "|c>: empty circuit module path");
                return constant(0);
            }
            if (path[0] != '/') {
                std::string source = LOCATION_FILE(at(value));
                size_t slash = source.find_last_of('/');
                if (slash != std::string::npos)
                    path = source.substr(0, slash + 1) + path;
            }
            std::ifstream file(path, std::ios::binary | std::ios::ate);
            auto size = file.tellg();
            if (!file || size <= 0 || size > 64 * 1024 * 1024 ||
                (size_t)size > 64 * 1024 * 1024 - embedded_module_bytes) {
                error_at(at(value),
                         "|c>: cannot read circuit module or embedded modules exceed 64 MiB");
                return constant(0);
            }
            std::string module((size_t)size, '\0');
            file.seekg(0);
            file.read(&module[0], size);
            if (!file) {
                error_at(at(value), "|c>: cannot read complete circuit module");
                return constant(0);
            }
            embedded_module_bytes += module.size();
            std::string ids = "[";
            for (int j = 1; j < call_expr_nargs(value); ++j) {
                tree storage = strip(CALL_EXPR_ARG(value, j));
                auto found = variables.find(storage);
                if (found == variables.end() || !found->second.lowered || found->second.moved ||
                    found->second.released || found->second.derived ||
                    dependent(found->second.id) || readonly_quantum_borrows.count(storage)) {
                    error_at(at(value),
                             "|c>: circuit module needs available mutable typed register borrows");
                    return constant(0);
                }
                auto &var = found->second;
                consume(var);
                if (j > 1)
                    ids += ',';
                ids += std::to_string(var.id);
                var.basis_known = var.pristine_uniform = var.measured = var.clean = false;
                var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
                ++var.epoch;
            }
            ids += ']';
            return emit_operation("{\"op\":\"qmodule\",\"ids\":" + ids + ",\"inverse\":" +
                                      (kind == "inverse_circuit" ? "true" : "false") +
                                      ",\"circuit\":" + module + control_json() + '}',
                                  at(value));
        }
        if (kind == "search") {
            tree storage = strip(CALL_EXPR_ARG(value, 0)), count = strip(CALL_EXPR_ARG(value, 2));
            auto found = variables.find(storage);
            if (!controls.empty() || found == variables.end() || !found->second.lowered ||
                found->second.moved || found->second.released || !found->second.pristine_uniform ||
                found->second.derived || found->second.is_float || dependent(found->second.id) ||
                readonly_quantum_borrows.count(storage)) {
                error_at(
                    at(value),
                    "|c>: search needs an independent pristine uniform mutable integer register under classical control");
                return constant(0);
            }
            std::string attempts_json;
            if (TREE_CODE(count) == INTEGER_CST) {
                if (!tree_fits_uhwi_p(count) || !tree_to_uhwi(count) ||
                    tree_to_uhwi(count) > 4096) {
                    error_at(at(value),
                             "|c>: search requires a constant attempt budget in 1..4096");
                    return constant(0);
                }
                attempts_json = std::to_string(tree_to_uhwi(count));
            } else if (!has_quantum(count) && INTEGRAL_TYPE_P(TREE_TYPE(count)) &&
                       TYPE_PRECISION(TREE_TYPE(count)) <= 64 && quantum_pure_expression(count)) {
                attempts_json = cpu_parameter(fold_convert(unsigned_type_node, count));
            } else {
                error_at(at(value),
                         "|c>: search requires a constant or pure CPU attempt budget in 1..4096");
                return constant(0);
            }
            auto &var = found->second;
            consume(var);
            std::set<unsigned> deps;
            std::string predicate = expression(CALL_EXPR_ARG(value, 1), deps);
            if (deps.size() != 1 || !deps.count(var.id))
                error_at(at(value), "|c>: search predicate must depend only on its input");
            std::string operation =
                "{\"op\":\"qsearch\",\"id\":" + std::to_string(var.id) +
                (var.lower != 0
                     ? ",\"lower\":" + interval_bound_json(var.lower, var.width, var.is_signed)
                     : "") +
                ",\"upper\":" + interval_bound_json(var.upper, var.width, var.is_signed) +
                ",\"attempts\":" + attempts_json + ",\"predicate\":" + predicate + '}';
            var.measured = true;
            var.pristine_uniform = var.basis_known = var.clean = false;
            var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
            ++var.epoch;
            return fold_convert(boolean_type_node, emit_operation(operation, at(value)));
        }
        if (kind == "fourier" || kind == "inverse_fourier") {
            tree storage = strip(CALL_EXPR_ARG(value, 0));
            auto found = variables.find(storage);
            tree list = alloc_stmt_list();
            cleanup(&list);
            if (found == variables.end() || !found->second.lowered || found->second.moved ||
                found->second.released || found->second.derived || found->second.is_float ||
                dependent(found->second.id)) {
                error_at(
                    at(value),
                    "|c>: Fourier transform needs available owned integer storage without pending inverse dependencies");
                return list;
            }
            auto &var = found->second;
            consume(var);
            taint_uniform(var.id);
            for (const auto &control : controls)
                taint_uniform(control.first);
            var.basis_known = var.pristine_uniform = var.clean = var.measured = false;
            var.range_max = var.width == 64 ? UINT64_MAX : ((uint64_t{1} << var.width) - 1);
            ++var.epoch;
            append(&list,
                   emit_operation(
                       "{\"op\":\"qfourier\",\"id\":" + std::to_string(var.id) + ",\"inverse\":" +
                           (kind == "inverse_fourier" ? "true" : "false") + control_json() + '}',
                       at(value)));
            return list;
        }
        if (kind == "phase") {
            tree angle = CALL_EXPR_ARG(value, 0);
            bool pure_angle = quantum_pure_expression(angle);
            if (has_quantum(angle) ||
                (!controls.empty() && TREE_SIDE_EFFECTS(angle) && !pure_angle)) {
                error_at(
                    at(value),
                    "|c>: phase angle must be classical and cannot perform CPU effects under coherent control");
                return constant(0);
            }
            for (const auto &control : controls)
                taint_uniform(control.first);
            tree literal = fold(angle);
            if (TREE_CODE(literal) == REAL_CST) {
                char number[128];
                real_to_decimal(number, TREE_REAL_CST_PTR(literal), sizeof number, 0, 1);
                if (!std::isfinite(std::strtod(number, nullptr))) {
                    error_at(at(value), "|c>: phase requires a finite angle");
                    return constant(0);
                }
                return emit_operation("{\"op\":\"qphase\",\"angle\":" + std::string(number) +
                                          control_json() + '}',
                                      at(value));
            }
            if (!controls.empty() && pure_angle) {
                tree list = alloc_stmt_list();
                std::set<unsigned> previous_parameters = active_cpu_parameters;
                std::string deferred;
                if (phase_angle_expression(angle, deferred, &list)) {
                    append(&list,
                           emit_operation("{\"op\":\"qphase\",\"angle_expr\":" + deferred +
                                              control_json() + '}',
                                          at(value)));
                    return list;
                }
                active_cpu_parameters = previous_parameters;
            }
            std::string operation = "{\"op\":\"qphase\",\"dynamic\":true" + control_json() + '}';
            instructions.push_back(operation);
            if (!apply_phase_fn) {
                tree args = tree_cons(NULL_TREE, void_type_node, NULL_TREE);
                args = tree_cons(NULL_TREE, double_type_node, args);
                args = tree_cons(NULL_TREE, build_pointer_type(char_type_node), args);
                apply_phase_fn = build_fn_decl(
                    "__cket_apply_phase", build_function_type(long_long_unsigned_type_node, args));
                TREE_PUBLIC(apply_phase_fn) = DECL_EXTERNAL(apply_phase_fn) =
                    DECL_ARTIFICIAL(apply_phase_fn) = 1;
            }
            return build_call_expr_loc(
                at(value),
                apply_phase_fn,
                2,
                build_string_literal(operation.size() + 1, operation.c_str()),
                lower_node(angle));
        }
        if (kind == "phase_flip") {
            for (const auto &control : controls)
                taint_uniform(control.first);
            return emit_operation(
                "{\"op\":\"qphase\",\"angle\":3.141592653589793" + control_json() + '}', at(value));
        }
        if (kind == "measure" || kind == "reset") {
            if (!controls.empty() || saw_return) {
                error_at(
                    at(value),
                    "|c>: measurement/reset requires explicit classical control and a proven register lifetime");
                return constant(0);
            }
            if (kind == "measure" &&
                !measurement_storage(CALL_EXPR_ARG(value, 0), TREE_TYPE(value)))
                return lower_expression_measurement(value);
            tree arg = strip(CALL_EXPR_ARG(value, 0));
            auto found = variables.find(arg);
            if (found == variables.end() || !found->second.lowered || found->second.released ||
                found->second.moved) {
                error_at(at(value), "|c>: measurement/reset requires available quantum storage");
                return constant(0);
            }
            auto &var = found->second;
            consume(var);
            taint_uniform(var.id);
            // This explicit destruction consumes the computed output. Do not
            // automatically inverse that output before the requested measure.
            bool was_clean = var.clean;
            var.measured = true;
            var.pending_destruction = true;
            var.clean = false;
            tree list = alloc_stmt_list();
            cleanup(&list);
            materialize_observed_dependents(var.id, at(value), &list);
            var.clean = was_clean;
            if (dependent(var.id)) {
                var.pending_destruction = false;
                error_at(
                    at(value),
                    "|c>: measurement/reset would invalidate a live computed quantum value; use or uncompute it first");
                return constant(0);
            }
            tree call;
            if (kind == "measure") {
                if (!measure_fn)
                    measure_fn = runtime_function("__cket_measure", 1);
                call = build_call_expr_loc(at(value), measure_fn, 1, constant(var.id));
                instructions.push_back("{\"op\":\"qmeasure\",\"id\":" + std::to_string(var.id) +
                                       ",\"result\":\"m" + std::to_string(next_measurement++) +
                                       "\",\"width\":" + std::to_string(var.width) + '}');
                var.measured = true;
                ++var.epoch;
            } else {
                call = emit_operation("{\"op\":\"qreset\",\"id\":" + std::to_string(var.id) + '}',
                                      at(value));
                var.measured = var.clean = var.basis_known = true;
                var.lower = var.upper = var.range_max = 0;
                ++var.epoch;
                var.derived = false;
                var.dependencies.clear();
                var.creation.clear();
            }
            var.pending_destruction = false;
            // GCC COMPOUND_EXPR preserves cleanup-before-measure inside printf/initializers.
            tree sequence;
            if (kind == "measure" && SCALAR_FLOAT_TYPE_P(TREE_TYPE(value))) {
                tree bits_type = TYPE_PRECISION(TREE_TYPE(value)) == 32
                                     ? unsigned_type_node
                                     : long_long_unsigned_type_node;
                sequence = build1_loc(
                    at(value), VIEW_CONVERT_EXPR, TREE_TYPE(value), fold_convert(bits_type, call));
            } else
                sequence = fold_convert(TREE_TYPE(value), call);
            std::vector<tree> prefix;
            for (auto it = tsi_start(list); !tsi_end_p(it); tsi_next(&it))
                prefix.push_back(tsi_stmt(it));
            for (auto it = prefix.rbegin(); it != prefix.rend(); ++it)
                sequence = build2(COMPOUND_EXPR, TREE_TYPE(sequence), *it, sequence);
            return sequence;
        }
        if (!kind.empty()) {
            error_at(at(value), "|c>: preparation/find is only valid as a quant initializer");
            return constant(0);
        }
        if (quantum_heap_queries.count(get_callee_fndecl(value)))
            return value;
        if (!controls.empty()) {
            error_at(
                at(value),
                "|c>: classical calls and I/O cannot execute coherently inside a quantum if (%s)",
                get_callee_fndecl(value) ? name_of(get_callee_fndecl(value)).c_str()
                                         : "<indirect>");
            return value;
        }
        if (has_quantum(value)) {
            error_at(
                at(value),
                "|c>: classical call arguments cannot read quantum values; measure explicitly");
            return value;
        }
        auto contains_cket_runtime_call = [](tree root_node) -> bool {
            if (!root_node)
                return false;
            auto probe = [](tree *sub, int *walk, void *) -> tree {
                if (*sub && TREE_CODE(*sub) == CALL_EXPR) {
                    tree fn = get_callee_fndecl(*sub);
                    if (fn && name_of(fn).compare(0, 7, "__cket_") == 0)
                        return *sub;
                }
                if (DECL_P(*sub) || TYPE_P(*sub))
                    *walk = 0;
                return NULL_TREE;
            };
            return walk_tree(&root_node, probe, nullptr, nullptr) != NULL_TREE;
        };
        if (CALL_EXPR_FN(value))
            CALL_EXPR_FN(value) = lower_node(CALL_EXPR_FN(value));
        if (CALL_EXPR_STATIC_CHAIN(value))
            CALL_EXPR_STATIC_CHAIN(value) = lower_node(CALL_EXPR_STATIC_CHAIN(value));
        int nargs = call_expr_nargs(value);
        bool has_cket_arg = false;
        for (int i = 0; i < nargs; ++i) {
            CALL_EXPR_ARG(value, i) = lower_node(CALL_EXPR_ARG(value, i));
            if (contains_cket_runtime_call(CALL_EXPR_ARG(value, i)))
                has_cket_arg = true;
        }
        if (has_cket_arg && nargs >= 2) {
            tree seq = alloc_stmt_list();
            bool any_hoisted = false;
            for (int i = 0; i < nargs; ++i) {
                tree arg = CALL_EXPR_ARG(value, i);
                tree s = strip(arg);
                if (!arg || !TREE_TYPE(arg) || VOID_TYPE_P(TREE_TYPE(arg)) ||
                    !COMPLETE_TYPE_P(TREE_TYPE(arg)) || TREE_CODE(s) == INTEGER_CST ||
                    TREE_CODE(s) == REAL_CST || TREE_CODE(s) == STRING_CST ||
                    TREE_CODE(s) == ADDR_EXPR)
                    continue;
                std::string tname = "__cket_carg_" + std::to_string(next_cpu_arg_temp++);
                tree atype = TYPE_MAIN_VARIANT(TREE_TYPE(arg));
                tree tmp = build_decl(at(value), VAR_DECL, get_identifier(tname.c_str()), atype);
                DECL_CONTEXT(tmp) = active_function;
                DECL_ARTIFICIAL(tmp) = 1;
                DECL_CHAIN(tmp) = cpu_patch_locals;
                cpu_patch_locals = tmp;
                append(&seq, build1_loc(at(value), DECL_EXPR, void_type_node, tmp));
                append(&seq,
                       build2_loc(at(value), MODIFY_EXPR, atype, tmp, fold_convert(atype, arg)));
                CALL_EXPR_ARG(value, i) = fold_convert(TREE_TYPE(arg), tmp);
                any_hoisted = true;
            }
            if (any_hoisted)
                return build2_loc(at(value), COMPOUND_EXPR, TREE_TYPE(value), seq, value);
        }
        return value;
    }
    if (quantum(value)) {
        error_at(
            at(value),
            "|c>: a quantum value cannot become a CPU value implicitly; use measure explicitly");
        return value;
    }
    if (DECL_P(value) || TYPE_P(value))
        return value;
    if (code == GOTO_EXPR && !variables.empty()) {
        error_at(
            at(value),
            "|c>: backward goto cycle or goto across coherent control branch scope requires CFG lifetime analysis");
        return value;
    }
    if (code == SWITCH_STMT && (has_quantum(value) || !controls.empty())) {
        error_at(
            at(value),
            "|c>: switch with quantum effects requires structured cases ending in break, return or continue without fallthrough");
        return value;
    }
    if (has_quantum(value)) {
        error_at(
            at(value),
            "|c>: this C context cannot consume an unmeasured quantum result; use quant output storage or explicit measure");
        return value;
    }
    if (!controls.empty() &&
        (code == MODIFY_EXPR || code == INIT_EXPR || code == GOTO_EXPR || code == BREAK_STMT ||
         code == CONTINUE_STMT || code == PREINCREMENT_EXPR || code == POSTINCREMENT_EXPR ||
         code == PREDECREMENT_EXPR || code == POSTDECREMENT_EXPR || code == ASM_EXPR)) {
        error_at(at(value),
                 "|c>: classical side effects cannot execute inside coherent quantum control");
        return value;
    }
    // GCC knows how to walk constructors, lists, vectors and variable-arity
    // nodes. Skip the root once, then rewrite each child with this pass.
    bool root = true;
    auto children = [](tree *node, int *walk, void *data) -> tree {
        bool &first = *static_cast<bool *>(data);
        if (first) {
            first = false;
            return NULL_TREE;
        }
        *walk = 0;
        *node = lower_node(*node);
        return NULL_TREE;
    };
    walk_tree(&value, children, &root, nullptr);
    return value;
}
