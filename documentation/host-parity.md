# Host parity with ctang

ctang, the engine lang-tang replaces, offered its host a set of capabilities. Several were lost
when lang-tang was first written. Nobody decided to drop them, and nothing compared the old engine's
host surface with the new one. This file is that comparison. It is checked: `make check-host-parity`
(part of `make test`) reads it and fails when any of these is true:

- a capability row names neither a lang-tang test nor a divergence-ledger row;
- a row names a test that `tests/` does not define, or a ledger row that
  [divergence-ledger.md](divergence-ledger.md) does not have;
- ctang's `namespace.h` (installed with ctang, found through its pkg-config package) maps a public
  name that no pattern in "Public names" below matches;
- a pattern matches no name, or names a capability row that does not exist.

Before it passes, the gate must also fail on three planted copies of this file: one row stripped of its
tests and its ledger row, a test name that does not exist, and a pattern taken out. A gate that cannot
fail passes on anything.

A **test** is written `Suite.Name`, as Google Test names it: the test the gate looks for is
`TEST(Suite, Name)`, `TEST_F(Suite, Name)` or `TEST_P(Suite, Name)` in a file under `tests/`. A
**ledger row** is written `D-NNN`. A cell with nothing in it is `-`.

## Capabilities

Dispositions: **Restored** (ctang had it, lang-tang lost it, and it is back); **Completed** (ctang
declared it and never made it work); **Kept** (lang-tang has it, possibly in another form, or departs
from it on purpose, with a ledger row). Every operation on a host-defined value is made in both tiers.
The compiled half of rows 2 to 11, 14 and 15 is `JitCustom.EveryOperationOnAnInstanceIsMadeFromCompiledCodeWithTheInterpretersAnswersAndNoExit`,
which runs the custom-type corpus with every function compiled at its first poll and compares answers,
output, fuel and frames with the interpreter's.

| # | Capability | ctang | Disposition | Tests | Ledger |
|---|---|---|---|---|---|
| 1 | Host-defined value types | `GTA_Computed_Value_VTable` | Restored | `TypeRegistry.AddCopiesTheDescriptorSoTheHostsStructNeedNotLive`, `TypeRegistry.AttachingSealsItAndASealedRegistryRefusesAdd`, `Custom.AnInstanceIsOfTheCustomKindAndOfItsType`, `Custom.SlotsAndBytesAreBoundsChecked` | D-032 |
| 2 | Arithmetic on host types (`+ - * / %`, unary `-`) | vtable slots | Restored | `Custom.TheLeftOperandsOperationAnswersWithSelfIsLhs`, `Custom.NegateAttributeIndexAndSliceReachTheType`, `JitCustom.EveryOperationOnAnInstanceIsMadeFromCompiledCodeWithTheInterpretersAnswersAndNoExit` | D-033 |
| 3 | Reflected binary operators | `BINARY_OPERATION_TRY_OR_REVERSE` | Restored | `Custom.ABuiltInLeftOperandReflectsToTheCustomRightOperand`, `Custom.ADeclineAllocatesNothingAndTheErrorIsMadeOnlyAfterBothDeclined`, `Custom.AnErrorOperandIsTheValueAndTheTypeIsNotAsked` | D-034 |
| 4 | The in-place assignment hint (`is_assignment`) | vtable argument | Restored | `Custom.ACompoundAssignmentTellsTheOperation`, `JitCustom.ACompoundAssignmentInPlaceIsToldItsFlagAtEveryHitOfItsSite` | D-035 |
| 5 | Comparisons and equality on host types | vtable slots, reflected | Restored | `Custom.ComparisonsReachTheOperationWithReflection`, `Custom.EqualityIsIdentityUnlessTheTypeSaysOtherwise`, `Custom.AnErrorAnElementsEqualAnswersIsTheContainerComparisonsValue` | D-036 |
| 6 | Attribute `.` on host types | `period` | Restored | `Custom.NegateAttributeIndexAndSliceReachTheType`, `Custom.AnOperationATypeLacksOrDeclinesIsTheLanguagesError` | D-037 |
| 7 | Index, assign-index and slice | vtable slots | Restored | `Custom.NegateAttributeIndexAndSliceReachTheType` | D-038 |
| 8 | `for (x : v)` over a host type | `iterator_get`, `iterator_next` | Restored | `TypeOps.ForOverAHostCollectionIteratesItsItems`, `TypeOps.TheIteratorMayBeTheInstanceItself`, `TypeOps.ANextThatErrorsEndsTheLoopAndTheErrorIsItsValue`, `JitCustom.ALoopOverAValueThatIsNotIterableIsTheInterpretersErrorFromCompiledCode` | D-039 |
| 9 | Casts (`as int/float/bool/string`) | `cast` | Restored | `TypeOps.ACastIsAskedFirstForAllFourTargets`, `TypeOps.ADeclinedCastFallsToTheDefaults`, `TypeOps.ADeclinedCastToStringFallsToToStringAndToBoolToTruthy` | D-040 |
| 10 | Truthiness | per-object `is_true` | Restored | `TypeOps.EveryTruthTestAsksTheType`, `TypeOps.TruthTestsInLoopsAndConditionals`, `TypeOps.ATruthyThatErrorsIsTheExpressionsValue` | D-041 |
| 11 | Rendering: `print` with tagged segments, and `to_string` | `print`, `to_string` | Restored | `TypeOps.PrintAppendsTheAnswerWithItsOwnTag`, `TypeOps.PrintFallsBackToToStringAndThenToNothing`, `TypeOps.ToStringIsTheElementTextAndTheCastAndConcatenationOfAContainer` | D-042 |
| 12 | Copy semantics when stored | `deep_copy`, `requires_deep_copy` | Restored | `ValueTypes.AnInstanceInsideACopiedContainerIsCopiedToo`, `ValueTypes.ACopyPastTheDepthLimitIsTheRecursionLimit`, `ValueTypes.AFailedCopyThroughTheHandleAPIStoresNothingAndIsTheCallsAnswer` | D-043 |
| 13 | Releasing a host type's resources | `destroy` | Restored, as a finalizer | `Finalizers.EveryUnreachableInstanceIsFinalizedOnceWithItsBytesInEveryArm`, `Finalizers.LiveInstancesAreFinalizedOnceWhenTheContextGoesEvenAfterTheHostLetItsRegistryGo`, `Finalizers.TortureAndRelocationFinalizeExactlyTheInstancesMade` | D-044 |
| 14 | A host type acting as an error | per-object `is_error` | Restored | `TypeOps.AMarkedInstanceContaminatesWhereAnEngineErrorDoes`, `TypeOps.AMarkedInstanceIsNotAnEngineError`, `TypeOps.AMarkedInstanceIsFalsyAndTheTypeIsNotAsked` | D-045 |
| 15 | Callable objects (`obj(args)`) | `call`, declared and never dispatched | Completed | `TypeOps.ACallableObjectIsCalledWithItsArgumentsAsHandles`, `TypeOps.ACallWithNoEntryOrADeclineIsInvalidFunctionCallAndAnErrorIsTheValue`, `JitCustom.ACalleeThatIsNoInstanceAndNoResumableNativeKeepsItsExit` | D-046 |
| 16 | Attributes added to built-in types (`s.slug`) | `gta_program_set_type_attribute` | Restored | `TypeOps.AHostAttributeIsReadOnAString`, `TypeOps.ABuiltInNameAlwaysWins`, `TypeOps.HostAttributesOnEveryKindTheyMayBeAddedTo` | D-047 |
| 17 | Host-built arrays, maps and scalars | `gta_computed_value_array_create`, the map and scalar constructors | Restored | `HostValues.ANestedValueIsReadWithEachLeafInItsOwnEncoding`, `HostValues.AMapKeyKeepsItsTag`, `HostValues.ATemplateIteratesAHostArrayOfMapsAndPrintsEachField`, `Description.ACycleIsRefusedWhateverItsLength` | D-048 |
| 18 | A factory that answers any value, a library included | `GTA_Library_Callback` | Restored | `HandleFactory.AFactoryAnswersALibraryAndUseReadsItsMembers`, `HandleFactory.AnAnswerOfAnyKindAndFalseIsNull`, `HandleFactory.IsNeverCalledAtRegistrationOrWhenNothingReachesIt` | D-049 |
| 19 | A native bound to an object (methods) | `gta_computed_value_function_native_create(callback, bound, context)` | Restored | `BoundNative.EachObjectsMethodReadsItsOwnValue`, `BoundNative.ANativeBoundToNothingSeesNullAndOneBoundToAContainerSeesACopy` | D-050 |
| 20 | A native that reads any argument (containers, tagged strings) | the argument values themselves | Restored | `Handles.AnArgumentIsReadThroughAHandleWhateverItsKind`, `Handles.AnArrayOfMapsIsWalkedWithTheTagsOfEveryString` | D-051 |
| 21 | A native that answers any value | a computed value of any kind | Restored | `Handles.ANativeAnswersAContainerItBuiltAndTheProgramPrintsEachLeafPerItsTag`, `NativeFunction.EveryKindOfAnswerArrivesAsThatKind` | D-052 |
| 22 | A host context reachable from callbacks | `context->user_data` | Restored | `HostContext.ANativeReadsTheContextOfTheExecutionThatRunsIt`, `HostContext.AFactoryAndAValueFactoryReadItToo` | D-053 |
| 23 | A host-writable, language-wide library layer | `GTA_Language.library` | Restored | `LanguageLayer.AMemberIsFoundAfterTheProgramsAndBeforeTheBuiltIns`, `LanguageLayer.ItHoldsNativesTemplatesFactoriesAndLibrariesLikeAnyOther` | D-054 |
| 24 | Streaming output | the `PRINT_TO_STDOUT` flag | Restored, as an output sink | `OutputSink.EachPrintIsDeliveredWhole_InOrder_WithItsTagAndMatchesTheBuffer`, `OutputSink.ARefusalRollsBackThatPrintAndTheRunGoesOn`, `OutputSink.CompiledCodeDeliversTheSameBytesAsTheInterpreter` | D-055 |
| 25 | Public string helpers (concat, substring, render, html_encode) | `unicodeString.h` | Restored | `UnicodeStringHelpers.ConcatFindsGraphemesAgainAcrossTheJoin`, `UnicodeStringHelpers.ConcatKeepsEachRunsTagAndJoinsEqualOnes`, `UnicodeStringHelpers.HtmlEncodeIsTheHtmlTagWithoutAString` | D-056 |
| 26 | A per-object attribute table | a field ctang never read | Kept, as row 6 (a type's `attribute_get` and `attribute_set`) | `Custom.NegateAttributeIndexAndSliceReachTheType` | - |
| 27 | Errors, budgets, pause and resume, snapshots, the debugger | partly absent | Kept (lang-tang has more) | `ErrorList.APrintedErrorIsListedWithItsTemplateAndOrigin`, `Pause.RaisingTheBudgetAndResumingFinishesABoundedLoop`, `Snapshot.APausedRunRestoredOnAnotherThreadFinishesAsTheUninterruptedRunDoes`, `Natives.ARepetitionOfAHugeArrayUnderAMemoryBudgetRunsACollectionAndThenStops` | - |
| 28 | Controls for the bytecode and the JIT | flags and the environment | Kept, as the JIT threshold and `JIT=no` | `Jit.AThresholdOfTwoHundredPollsCompilesAfterTwoHundredAndZeroMeansNever`, `Jit.AnExecutionThatTakesTheEnvironmentsThresholdGivesTheInterpretersRun` | - |
| 29 | A host-created random generator | `rng_create_seeded` | Kept, as seed sequences | `Random.AnotherMasterSeedGivesAnotherSequence`, `Random.ANegativeSeedIsItsTwosComplementAndSetSeedReseedsAndReturnsTheGenerator` | D-003 |
| 30 | Libraries a host registers for `use` | `gta_library_*` | Kept | `Library.Load`, `Library.UseAs`, `HostValues.AMemberAndANestedLibraryBothHoldDescriptions`, `Builtins.MathAndItsAbsentMembers` | - |
| 31 | Programs: parse and compile a script or a template, and run it | `gta_program_*` | Kept | `Program.AnEmptySourceCompilesToAProgramThatDoesNothing`, `Execute.Template`, `CompileErrors.EachRefusalNamesItsLineAndColumn`, `Execution.AProgramIsSharedByContextsOnDifferentThreads` | - |
| 32 | An execution: one run's state, its output and its result for the host | `gta_execution_context_*` | Kept | `Execution.ARunThatEndedStaysEndedWhenRunAgain`, `Execution.TheAccessorsAnswerForNullAndForAnExecutionThatNeverRan`, `Output.EachEncodingIsAppliedToItsOwnSegment` | - |
| 33 | Tang functions as values | `gta_computed_value_function_*` | Kept | `Function.Simple`, `Function.TheWrongNumberOfArgumentsIsAnError`, `NativeFunction.ANativeValueIsAFunctionAndCanBeStored` | - |

## Public names

Every name ctang's `namespace.h` maps into its version namespace, accounted for by a pattern (`*`
matches any run of characters, `?` one). A pattern either names the capability rows above that cover
it, or `-` with the reason the name is no capability of a host's.

| Names | Rows | Account |
|---|---|---|
| `GTA_Ast_*` `gta_ast_*` `GTA_PARSER_*` `gta_tang_*` `GTA_Binary_Type` `GTA_Unary_Type` `GTA_Cast_Type` `GTA_Print_Type` | - | ctang's parser and syntax tree, which it exported for its own compiler. A host of lang-tang gives a source and gets a program (row 31); the tree is the engine's |
| `GTA_Bytecode*` `gta_bytecode_*` `gta_program_bytecode_print` `gta_virtual_machine_*` `gta_program_execute_bytecode` `GTA_Compiler_Context` `gta_compiler_context_*` `GTA_Variable_Scope` `gta_variable_scope_*` `GTA_Function_Converter` | 28 | ctang's bytecode compiler and virtual machine. lang-tang's are internal; a host chooses only whether code is compiled |
| `gta_*__x86_64` `gta_program_compile_binary__*` `gta_program_execute_binary` `GTA_JIT_Function_Converter` `GTA_Register` `GTA_Condition_Code` `gta_binary_*` | 28 | ctang's JIT and its x86-64 emitters. lang-tang's JIT is runtime-jit's backends, with no emitter in its API |
| `GTA_HashX*` `GTA_VectorX` `GTA_TypeX_Union` `GTA_Iterator_Advance` `GTA_Iterator_Destroy` | - | aliases of cutil's containers and of an iterator's callbacks, which ctang's internals used; nothing a host does with lang-tang takes them |
| `GTA_Integer` `GTA_UInteger` `GTA_Float` | 17, 21 | number typedefs; lang-tang's API takes `int64_t` and `double` |
| `GTA_Garbage_Collector_Allocations_List` `gta_allocator` | 27 | ctang's allocation list and allocator hooks; lang-tang's heap is runtime-heap's, under the execution's memory budget |
| `GTA_Language` `gta_language_*` | 23 | the language-wide layer |
| `GTA_Library` `GTA_Library_Callback` `gta_library_create*` `gta_library_destroy*` `gta_library_add_*` `gta_library_get_*` | 18, 30 | libraries and their factories |
| `gta_library_math_load` `gta_library_random_load` | 29, 30 | the built-in `math` and `random` libraries |
| `GTA_Program` `GTA_Program_Flags` `gta_program_create*` `gta_program_destroy*` `gta_program_execute` `gta_program_get_singleton` `gta_program_set_singleton` | 31 | programs |
| `gta_program_get_type_attribute` `gta_program_set_type_attribute` `GTA_Computed_Value_Attribute_Callback` `GTA_Computed_Value_Attribute_Pair` | 16, 26 | attributes on built-in types, and ctang's per-object attribute table |
| `GTA_Execution_Context` `GTA_Execution_Context_Global_Create` `gta_execution_context_*` | 22, 32 | the execution and its host context |
| `GTA_Unicode_*` `gta_unicode_string_*` `GTA_String_Type` | 25 | tagged strings and their helpers |
| `GTA_Computed_Value` `GTA_Computed_Value_VTable` `GTA_Computed_Value_Vector` `gta_computed_value_create*` `gta_computed_value_destroy*` `gta_computed_value_generic_*` | 1 | the value and its per-type table |
| `gta_computed_value_add*` `gta_computed_value_subtract*` `gta_computed_value_multiply*` `gta_computed_value_divide*` `gta_computed_value_modulo*` `gta_computed_value_negative*` | 2, 3, 4 | arithmetic, reflected, with the assignment hint |
| `gta_computed_value_less*` `gta_computed_value_greater*` `gta_computed_value_equal*` `gta_computed_value_not_equal*` | 5 | comparisons and equality |
| `gta_computed_value_period*` | 6 | attributes |
| `gta_computed_value_index*` `gta_computed_value_assign_index*` `gta_computed_value_slice*` | 7 | index, its store, and slice |
| `GTA_Computed_Value_Iterator` `gta_computed_value_iterator_*` | 8 | iteration |
| `gta_computed_value_cast*` | 9 | casts |
| `gta_computed_value_print*` `gta_computed_value_to_string*` | 11 | rendering |
| `gta_computed_value_deep_copy*` | 12 | copy semantics |
| `GTA_Computed_Value_Error` `gta_computed_value_error_*` | 14, 27 | the error values |
| `gta_computed_value_call*` | 15 | calls of a value |
| `GTA_Computed_Value_Array` `gta_computed_value_array_*` `GTA_Computed_Value_Map` `gta_computed_value_map_*` | 17 | host-built containers |
| `GTA_Computed_Value_Boolean` `GTA_Computed_Value_Integer` `GTA_Computed_Value_Float` `GTA_Computed_Value_String` `gta_computed_value_boolean_*` `gta_computed_value_integer_*` `gta_computed_value_float_*` `gta_computed_value_string_*` `gta_computed_value_null*` | 17, 21 | host-built scalars, and a native's answer of any kind |
| `GTA_Computed_Value_Library` `GTA_Computed_Value_Library_Attribute_Pair` `gta_computed_value_library_*` | 18 | a library as a value |
| `GTA_Computed_Value_Function_Native` `gta_computed_value_function_native_*` | 19, 20, 21 | natives, bound and of any arity and answer |
| `GTA_Computed_Value_Function` `gta_computed_value_function_*` | 33 | Tang functions as values |
| `GTA_Computed_Value_RNG` `gta_computed_value_rng_*` `gta_computed_value_random_*` | 29 | random generators |
