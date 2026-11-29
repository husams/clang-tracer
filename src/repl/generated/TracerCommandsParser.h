
// Generated from src/repl/TracerCommands.g4 by ANTLR 4.13.2

#pragma once


#include "antlr4-runtime.h"




class  TracerCommandsParser : public antlr4::Parser {
public:
  enum {
    T__0 = 1, T__1 = 2, T__2 = 3, T__3 = 4, T__4 = 5, T__5 = 6, T__6 = 7, 
    T__7 = 8, T__8 = 9, T__9 = 10, T__10 = 11, T__11 = 12, T__12 = 13, T__13 = 14, 
    T__14 = 15, T__15 = 16, T__16 = 17, T__17 = 18, T__18 = 19, T__19 = 20, 
    T__20 = 21, T__21 = 22, T__22 = 23, T__23 = 24, T__24 = 25, T__25 = 26, 
    T__26 = 27, T__27 = 28, T__28 = 29, T__29 = 30, T__30 = 31, T__31 = 32, 
    T__32 = 33, T__33 = 34, T__34 = 35, T__35 = 36, T__36 = 37, T__37 = 38, 
    T__38 = 39, T__39 = 40, T__40 = 41, T__41 = 42, T__42 = 43, T__43 = 44, 
    T__44 = 45, T__45 = 46, T__46 = 47, T__47 = 48, T__48 = 49, T__49 = 50, 
    T__50 = 51, T__51 = 52, T__52 = 53, T__53 = 54, T__54 = 55, T__55 = 56, 
    T__56 = 57, T__57 = 58, T__58 = 59, T__59 = 60, T__60 = 61, T__61 = 62, 
    T__62 = 63, T__63 = 64, T__64 = 65, T__65 = 66, T__66 = 67, T__67 = 68, 
    T__68 = 69, T__69 = 70, T__70 = 71, T__71 = 72, T__72 = 73, T__73 = 74, 
    T__74 = 75, T__75 = 76, T__76 = 77, T__77 = 78, T__78 = 79, T__79 = 80, 
    T__80 = 81, T__81 = 82, T__82 = 83, T__83 = 84, T__84 = 85, T__85 = 86, 
    T__86 = 87, T__87 = 88, T__88 = 89, T__89 = 90, T__90 = 91, T__91 = 92, 
    T__92 = 93, T__93 = 94, T__94 = 95, T__95 = 96, T__96 = 97, T__97 = 98, 
    T__98 = 99, T__99 = 100, T__100 = 101, T__101 = 102, T__102 = 103, T__103 = 104, 
    T__104 = 105, T__105 = 106, T__106 = 107, T__107 = 108, T__108 = 109, 
    T__109 = 110, T__110 = 111, T__111 = 112, T__112 = 113, T__113 = 114, 
    T__114 = 115, T__115 = 116, T__116 = 117, T__117 = 118, T__118 = 119, 
    T__119 = 120, T__120 = 121, T__121 = 122, T__122 = 123, T__123 = 124, 
    T__124 = 125, T__125 = 126, T__126 = 127, T__127 = 128, T__128 = 129, 
    T__129 = 130, T__130 = 131, T__131 = 132, T__132 = 133, T__133 = 134, 
    T__134 = 135, T__135 = 136, T__136 = 137, T__137 = 138, T__138 = 139, 
    T__139 = 140, T__140 = 141, T__141 = 142, T__142 = 143, T__143 = 144, 
    T__144 = 145, T__145 = 146, T__146 = 147, T__147 = 148, T__148 = 149, 
    T__149 = 150, T__150 = 151, T__151 = 152, T__152 = 153, T__153 = 154, 
    T__154 = 155, T__155 = 156, T__156 = 157, T__157 = 158, T__158 = 159, 
    T__159 = 160, T__160 = 161, T__161 = 162, T__162 = 163, T__163 = 164, 
    T__164 = 165, T__165 = 166, T__166 = 167, T__167 = 168, T__168 = 169, 
    T__169 = 170, T__170 = 171, T__171 = 172, T__172 = 173, T__173 = 174, 
    T__174 = 175, T__175 = 176, T__176 = 177, T__177 = 178, T__178 = 179, 
    T__179 = 180, T__180 = 181, T__181 = 182, T__182 = 183, T__183 = 184, 
    T__184 = 185, T__185 = 186, T__186 = 187, T__187 = 188, T__188 = 189, 
    T__189 = 190, T__190 = 191, T__191 = 192, T__192 = 193, T__193 = 194, 
    T__194 = 195, T__195 = 196, T__196 = 197, T__197 = 198, T__198 = 199, 
    T__199 = 200, T__200 = 201, T__201 = 202, T__202 = 203, T__203 = 204, 
    T__204 = 205, T__205 = 206, T__206 = 207, T__207 = 208, T__208 = 209, 
    T__209 = 210, T__210 = 211, T__211 = 212, T__212 = 213, T__213 = 214, 
    T__214 = 215, T__215 = 216, T__216 = 217, T__217 = 218, T__218 = 219, 
    T__219 = 220, T__220 = 221, T__221 = 222, T__222 = 223, T__223 = 224, 
    T__224 = 225, T__225 = 226, T__226 = 227, T__227 = 228, T__228 = 229, 
    T__229 = 230, T__230 = 231, T__231 = 232, T__232 = 233, T__233 = 234, 
    T__234 = 235, T__235 = 236, T__236 = 237, T__237 = 238, T__238 = 239, 
    T__239 = 240, T__240 = 241, T__241 = 242, T__242 = 243, T__243 = 244, 
    T__244 = 245, T__245 = 246, T__246 = 247, T__247 = 248, T__248 = 249, 
    T__249 = 250, T__250 = 251, T__251 = 252, T__252 = 253, T__253 = 254, 
    T__254 = 255, T__255 = 256, T__256 = 257, T__257 = 258, T__258 = 259, 
    T__259 = 260, T__260 = 261, T__261 = 262, T__262 = 263, T__263 = 264, 
    T__264 = 265, T__265 = 266, T__266 = 267, T__267 = 268, UINT = 269, 
    STRING = 270, SHELL = 271, METADATA_ONLY = 272, SQLITE = 273, STACK = 274, 
    CWD = 275, SIGNATURE = 276, MEMBER = 277, SNAPSHOT_RETURN_POINTEE = 278, 
    RECOVER = 279, PAYLOAD_LIMIT = 280, WORD = 281, WS = 282
  };

  enum {
    RuleLine = 0, RuleCommand = 1, RuleServer = 2, RuleServerOption = 3, 
    RuleAttach = 4, RuleProcesses = 5, RuleSessions = 6, RuleUse = 7, RuleStatus = 8, 
    RuleDetach = 9, RuleModules = 10, RuleModuleIndex = 11, RuleModuleBuildOption = 12, 
    RuleModuleQueryOption = 13, RuleModuleShowOption = 14, RuleModuleEmitOption = 15, 
    RuleThreads = 16, RuleSymbols = 17, RuleSymbolOption = 18, RuleProbe = 19, 
    RulePrepareOption = 20, RuleLimitOption = 21, RuleResolveOption = 22, 
    RuleValidateOption = 23, RuleDeployOption = 24, RuleInterceptor = 25, 
    RuleEvents = 26, RuleCollect = 27, RuleRecord = 28, RuleStreamOption = 29, 
    RuleCpp = 30, RuleShell = 31, RuleComplete = 32, RuleType = 33, RuleHelp = 34, 
    RuleQuit = 35, RuleBulkTrace = 36, RuleBulkTraceOption = 37, RuleValue = 38, 
    RuleKeyword = 39, RuleObjectProbe = 40, RuleObjectProbePrepareOption = 41, 
    RuleObjectProbeBindOption = 42, RuleLiveUpdate = 43, RuleLiveScanSelection = 44, 
    RuleLiveOption = 45, RuleObjectWatch = 46, RuleObjectOption = 47, RuleMemory = 48, 
    RuleProbeEntry = 49, RuleProbeReload = 50, RuleTargetLaunch = 51, RuleLaunchOption = 52, 
    RuleChildList = 53, RuleTargetCall = 54, RuleLocalPerf = 55, RuleTargetLibrary = 56, 
    RuleInstructions = 57, RuleInstructionOption = 58, RuleWatchpoint = 59, 
    RuleStackFilter = 60, RuleContextEventBytes = 61, RuleExtraCompileOption = 62, 
    RuleCwdOption = 63, RulePlugin = 64, RulePluginKeyword = 65
  };

  explicit TracerCommandsParser(antlr4::TokenStream *input);

  TracerCommandsParser(antlr4::TokenStream *input, const antlr4::atn::ParserATNSimulatorOptions &options);

  ~TracerCommandsParser() override;

  std::string getGrammarFileName() const override;

  const antlr4::atn::ATN& getATN() const override;

  const std::vector<std::string>& getRuleNames() const override;

  const antlr4::dfa::Vocabulary& getVocabulary() const override;

  antlr4::atn::SerializedATNView getSerializedATN() const override;


  class LineContext;
  class CommandContext;
  class ServerContext;
  class ServerOptionContext;
  class AttachContext;
  class ProcessesContext;
  class SessionsContext;
  class UseContext;
  class StatusContext;
  class DetachContext;
  class ModulesContext;
  class ModuleIndexContext;
  class ModuleBuildOptionContext;
  class ModuleQueryOptionContext;
  class ModuleShowOptionContext;
  class ModuleEmitOptionContext;
  class ThreadsContext;
  class SymbolsContext;
  class SymbolOptionContext;
  class ProbeContext;
  class PrepareOptionContext;
  class LimitOptionContext;
  class ResolveOptionContext;
  class ValidateOptionContext;
  class DeployOptionContext;
  class InterceptorContext;
  class EventsContext;
  class CollectContext;
  class RecordContext;
  class StreamOptionContext;
  class CppContext;
  class ShellContext;
  class CompleteContext;
  class TypeContext;
  class HelpContext;
  class QuitContext;
  class BulkTraceContext;
  class BulkTraceOptionContext;
  class ValueContext;
  class KeywordContext;
  class ObjectProbeContext;
  class ObjectProbePrepareOptionContext;
  class ObjectProbeBindOptionContext;
  class LiveUpdateContext;
  class LiveScanSelectionContext;
  class LiveOptionContext;
  class ObjectWatchContext;
  class ObjectOptionContext;
  class MemoryContext;
  class ProbeEntryContext;
  class ProbeReloadContext;
  class TargetLaunchContext;
  class LaunchOptionContext;
  class ChildListContext;
  class TargetCallContext;
  class LocalPerfContext;
  class TargetLibraryContext;
  class InstructionsContext;
  class InstructionOptionContext;
  class WatchpointContext;
  class StackFilterContext;
  class ContextEventBytesContext;
  class ExtraCompileOptionContext;
  class CwdOptionContext;
  class PluginContext;
  class PluginKeywordContext; 

  class  LineContext : public antlr4::ParserRuleContext {
  public:
    LineContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    CommandContext *command();
    antlr4::tree::TerminalNode *EOF();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LineContext* line();

  class  CommandContext : public antlr4::ParserRuleContext {
  public:
    CommandContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ServerContext *server();
    AttachContext *attach();
    ProcessesContext *processes();
    SessionsContext *sessions();
    UseContext *use();
    StatusContext *status();
    DetachContext *detach();
    ModulesContext *modules();
    ModuleIndexContext *moduleIndex();
    ThreadsContext *threads();
    SymbolsContext *symbols();
    ProbeContext *probe();
    InterceptorContext *interceptor();
    EventsContext *events();
    CollectContext *collect();
    RecordContext *record();
    CppContext *cpp();
    PluginContext *plugin();
    ShellContext *shell();
    CompleteContext *complete();
    TypeContext *type();
    HelpContext *help();
    QuitContext *quit();
    BulkTraceContext *bulkTrace();
    MemoryContext *memory();
    ProbeEntryContext *probeEntry();
    ProbeReloadContext *probeReload();
    TargetLaunchContext *targetLaunch();
    TargetCallContext *targetCall();
    LocalPerfContext *localPerf();
    InstructionsContext *instructions();
    WatchpointContext *watchpoint();
    TargetLibraryContext *targetLibrary();
    ChildListContext *childList();
    ObjectWatchContext *objectWatch();
    ObjectProbeContext *objectProbe();
    LiveUpdateContext *liveUpdate();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  CommandContext* command();

  class  ServerContext : public antlr4::ParserRuleContext {
  public:
    ServerContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<ServerOptionContext *> serverOption();
    ServerOptionContext* serverOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ServerContext* server();

  class  ServerOptionContext : public antlr4::ParserRuleContext {
  public:
    ServerOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    ContextEventBytesContext *contextEventBytes();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ServerOptionContext* serverOption();

  class  AttachContext : public antlr4::ParserRuleContext {
  public:
    AttachContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  AttachContext* attach();

  class  ProcessesContext : public antlr4::ParserRuleContext {
  public:
    ProcessesContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ProcessesContext* processes();

  class  SessionsContext : public antlr4::ParserRuleContext {
  public:
    SessionsContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  SessionsContext* sessions();

  class  UseContext : public antlr4::ParserRuleContext {
  public:
    UseContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  UseContext* use();

  class  StatusContext : public antlr4::ParserRuleContext {
  public:
    StatusContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  StatusContext* status();

  class  DetachContext : public antlr4::ParserRuleContext {
  public:
    DetachContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  DetachContext* detach();

  class  ModulesContext : public antlr4::ParserRuleContext {
  public:
    ModulesContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModulesContext* modules();

  class  ModuleIndexContext : public antlr4::ParserRuleContext {
  public:
    ModuleIndexContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<ModuleBuildOptionContext *> moduleBuildOption();
    ModuleBuildOptionContext* moduleBuildOption(size_t i);
    std::vector<ModuleQueryOptionContext *> moduleQueryOption();
    ModuleQueryOptionContext* moduleQueryOption(size_t i);
    std::vector<ModuleShowOptionContext *> moduleShowOption();
    ModuleShowOptionContext* moduleShowOption(size_t i);
    std::vector<ModuleEmitOptionContext *> moduleEmitOption();
    ModuleEmitOptionContext* moduleEmitOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModuleIndexContext* moduleIndex();

  class  ModuleBuildOptionContext : public antlr4::ParserRuleContext {
  public:
    ModuleBuildOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModuleBuildOptionContext* moduleBuildOption();

  class  ModuleQueryOptionContext : public antlr4::ParserRuleContext {
  public:
    ModuleQueryOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModuleQueryOptionContext* moduleQueryOption();

  class  ModuleShowOptionContext : public antlr4::ParserRuleContext {
  public:
    ModuleShowOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModuleShowOptionContext* moduleShowOption();

  class  ModuleEmitOptionContext : public antlr4::ParserRuleContext {
  public:
    ModuleEmitOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ModuleShowOptionContext *moduleShowOption();
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ModuleEmitOptionContext* moduleEmitOption();

  class  ThreadsContext : public antlr4::ParserRuleContext {
  public:
    ThreadsContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ThreadsContext* threads();

  class  SymbolsContext : public antlr4::ParserRuleContext {
  public:
    SymbolsContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<SymbolOptionContext *> symbolOption();
    SymbolOptionContext* symbolOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  SymbolsContext* symbols();

  class  SymbolOptionContext : public antlr4::ParserRuleContext {
  public:
    SymbolOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  SymbolOptionContext* symbolOption();

  class  ProbeContext : public antlr4::ParserRuleContext {
  public:
    ProbeContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    antlr4::tree::TerminalNode *UINT();
    std::vector<PrepareOptionContext *> prepareOption();
    PrepareOptionContext* prepareOption(size_t i);
    std::vector<ResolveOptionContext *> resolveOption();
    ResolveOptionContext* resolveOption(size_t i);
    std::vector<CwdOptionContext *> cwdOption();
    CwdOptionContext* cwdOption(size_t i);
    std::vector<DeployOptionContext *> deployOption();
    DeployOptionContext* deployOption(size_t i);
    std::vector<ValidateOptionContext *> validateOption();
    ValidateOptionContext* validateOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ProbeContext* probe();

  class  PrepareOptionContext : public antlr4::ParserRuleContext {
  public:
    PrepareOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *SIGNATURE();
    antlr4::tree::TerminalNode *MEMBER();
    antlr4::tree::TerminalNode *METADATA_ONLY();
    LimitOptionContext *limitOption();
    ExtraCompileOptionContext *extraCompileOption();
    CwdOptionContext *cwdOption();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  PrepareOptionContext* prepareOption();

  class  LimitOptionContext : public antlr4::ParserRuleContext {
  public:
    LimitOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *UINT();
    antlr4::tree::TerminalNode *WORD();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LimitOptionContext* limitOption();

  class  ResolveOptionContext : public antlr4::ParserRuleContext {
  public:
    ResolveOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    ExtraCompileOptionContext *extraCompileOption();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ResolveOptionContext* resolveOption();

  class  ValidateOptionContext : public antlr4::ParserRuleContext {
  public:
    ValidateOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ResolveOptionContext *resolveOption();
    LimitOptionContext *limitOption();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ValidateOptionContext* validateOption();

  class  DeployOptionContext : public antlr4::ParserRuleContext {
  public:
    DeployOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValidateOptionContext *validateOption();
    antlr4::tree::TerminalNode *UINT();
    antlr4::tree::TerminalNode *WORD();
    antlr4::tree::TerminalNode *SNAPSHOT_RETURN_POINTEE();
    StackFilterContext *stackFilter();
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  DeployOptionContext* deployOption();

  class  InterceptorContext : public antlr4::ParserRuleContext {
  public:
    InterceptorContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<ValidateOptionContext *> validateOption();
    ValidateOptionContext* validateOption(size_t i);
    std::vector<DeployOptionContext *> deployOption();
    DeployOptionContext* deployOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  InterceptorContext* interceptor();

  class  EventsContext : public antlr4::ParserRuleContext {
  public:
    EventsContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);
    antlr4::tree::TerminalNode *STACK();
    std::vector<StreamOptionContext *> streamOption();
    StreamOptionContext* streamOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  EventsContext* events();

  class  CollectContext : public antlr4::ParserRuleContext {
  public:
    CollectContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<StreamOptionContext *> streamOption();
    StreamOptionContext* streamOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  CollectContext* collect();

  class  RecordContext : public antlr4::ParserRuleContext {
  public:
    RecordContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<StreamOptionContext *> streamOption();
    StreamOptionContext* streamOption(size_t i);
    std::vector<antlr4::tree::TerminalNode *> SQLITE();
    antlr4::tree::TerminalNode* SQLITE(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  RecordContext* record();

  class  StreamOptionContext : public antlr4::ParserRuleContext {
  public:
    StreamOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *UINT();
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  StreamOptionContext* streamOption();

  class  CppContext : public antlr4::ParserRuleContext {
  public:
    CppContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> SHELL();
    antlr4::tree::TerminalNode* SHELL(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  CppContext* cpp();

  class  ShellContext : public antlr4::ParserRuleContext {
  public:
    ShellContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ShellContext* shell();

  class  CompleteContext : public antlr4::ParserRuleContext {
  public:
    CompleteContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  CompleteContext* complete();

  class  TypeContext : public antlr4::ParserRuleContext {
  public:
    TypeContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  TypeContext* type();

  class  HelpContext : public antlr4::ParserRuleContext {
  public:
    HelpContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  HelpContext* help();

  class  QuitContext : public antlr4::ParserRuleContext {
  public:
    QuitContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  QuitContext* quit();

  class  BulkTraceContext : public antlr4::ParserRuleContext {
  public:
    BulkTraceContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<BulkTraceOptionContext *> bulkTraceOption();
    BulkTraceOptionContext* bulkTraceOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  BulkTraceContext* bulkTrace();

  class  BulkTraceOptionContext : public antlr4::ParserRuleContext {
  public:
    BulkTraceOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  BulkTraceOptionContext* bulkTraceOption();

  class  ValueContext : public antlr4::ParserRuleContext {
  public:
    ValueContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *STRING();
    antlr4::tree::TerminalNode *WORD();
    antlr4::tree::TerminalNode *UINT();
    KeywordContext *keyword();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ValueContext* value();

  class  KeywordContext : public antlr4::ParserRuleContext {
  public:
    KeywordContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *RECOVER();
    antlr4::tree::TerminalNode *STACK();
    PluginKeywordContext *pluginKeyword();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  KeywordContext* keyword();

  class  ObjectProbeContext : public antlr4::ParserRuleContext {
  public:
    ObjectProbeContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<ObjectProbePrepareOptionContext *> objectProbePrepareOption();
    ObjectProbePrepareOptionContext* objectProbePrepareOption(size_t i);
    std::vector<ObjectProbeBindOptionContext *> objectProbeBindOption();
    ObjectProbeBindOptionContext* objectProbeBindOption(size_t i);
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ObjectProbeContext* objectProbe();

  class  ObjectProbePrepareOptionContext : public antlr4::ParserRuleContext {
  public:
    ObjectProbePrepareOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    ExtraCompileOptionContext *extraCompileOption();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ObjectProbePrepareOptionContext* objectProbePrepareOption();

  class  ObjectProbeBindOptionContext : public antlr4::ParserRuleContext {
  public:
    ObjectProbeBindOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ObjectProbeBindOptionContext* objectProbeBindOption();

  class  LiveUpdateContext : public antlr4::ParserRuleContext {
  public:
    LiveUpdateContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *RECOVER();
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<LiveOptionContext *> liveOption();
    LiveOptionContext* liveOption(size_t i);
    antlr4::tree::TerminalNode *UINT();
    std::vector<LiveScanSelectionContext *> liveScanSelection();
    LiveScanSelectionContext* liveScanSelection(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LiveUpdateContext* liveUpdate();

  class  LiveScanSelectionContext : public antlr4::ParserRuleContext {
  public:
    LiveScanSelectionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LiveScanSelectionContext* liveScanSelection();

  class  LiveOptionContext : public antlr4::ParserRuleContext {
  public:
    LiveOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *UINT();
    antlr4::tree::TerminalNode *PAYLOAD_LIMIT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LiveOptionContext* liveOption();

  class  ObjectWatchContext : public antlr4::ParserRuleContext {
  public:
    ObjectWatchContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<ObjectOptionContext *> objectOption();
    ObjectOptionContext* objectOption(size_t i);
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ObjectWatchContext* objectWatch();

  class  ObjectOptionContext : public antlr4::ParserRuleContext {
  public:
    ObjectOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ObjectOptionContext* objectOption();

  class  MemoryContext : public antlr4::ParserRuleContext {
  public:
    MemoryContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  MemoryContext* memory();

  class  ProbeEntryContext : public antlr4::ParserRuleContext {
  public:
    ProbeEntryContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    CwdOptionContext *cwdOption();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ProbeEntryContext* probeEntry();

  class  ProbeReloadContext : public antlr4::ParserRuleContext {
  public:
    ProbeReloadContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);
    ValueContext *value();
    std::vector<CwdOptionContext *> cwdOption();
    CwdOptionContext* cwdOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ProbeReloadContext* probeReload();

  class  TargetLaunchContext : public antlr4::ParserRuleContext {
  public:
    TargetLaunchContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<LaunchOptionContext *> launchOption();
    LaunchOptionContext* launchOption(size_t i);
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  TargetLaunchContext* targetLaunch();

  class  LaunchOptionContext : public antlr4::ParserRuleContext {
  public:
    LaunchOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    antlr4::tree::TerminalNode *CWD();
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LaunchOptionContext* launchOption();

  class  ChildListContext : public antlr4::ParserRuleContext {
  public:
    ChildListContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ChildListContext* childList();

  class  TargetCallContext : public antlr4::ParserRuleContext {
  public:
    TargetCallContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  TargetCallContext* targetCall();

  class  LocalPerfContext : public antlr4::ParserRuleContext {
  public:
    LocalPerfContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  LocalPerfContext* localPerf();

  class  TargetLibraryContext : public antlr4::ParserRuleContext {
  public:
    TargetLibraryContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  TargetLibraryContext* targetLibrary();

  class  InstructionsContext : public antlr4::ParserRuleContext {
  public:
    InstructionsContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();
    std::vector<InstructionOptionContext *> instructionOption();
    InstructionOptionContext* instructionOption(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  InstructionsContext* instructions();

  class  InstructionOptionContext : public antlr4::ParserRuleContext {
  public:
    InstructionOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *UINT();
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  InstructionOptionContext* instructionOption();

  class  WatchpointContext : public antlr4::ParserRuleContext {
  public:
    WatchpointContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<antlr4::tree::TerminalNode *> UINT();
    antlr4::tree::TerminalNode* UINT(size_t i);
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  WatchpointContext* watchpoint();

  class  StackFilterContext : public antlr4::ParserRuleContext {
  public:
    StackFilterContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  StackFilterContext* stackFilter();

  class  ContextEventBytesContext : public antlr4::ParserRuleContext {
  public:
    ContextEventBytesContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *UINT();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ContextEventBytesContext* contextEventBytes();

  class  ExtraCompileOptionContext : public antlr4::ParserRuleContext {
  public:
    ExtraCompileOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);
    std::vector<antlr4::tree::TerminalNode *> SHELL();
    antlr4::tree::TerminalNode* SHELL(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  ExtraCompileOptionContext* extraCompileOption();

  class  CwdOptionContext : public antlr4::ParserRuleContext {
  public:
    CwdOptionContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    antlr4::tree::TerminalNode *CWD();
    ValueContext *value();


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  CwdOptionContext* cwdOption();

  class  PluginContext : public antlr4::ParserRuleContext {
  public:
    PluginContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;
    std::vector<ValueContext *> value();
    ValueContext* value(size_t i);


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  PluginContext* plugin();

  class  PluginKeywordContext : public antlr4::ParserRuleContext {
  public:
    PluginKeywordContext(antlr4::ParserRuleContext *parent, size_t invokingState);
    virtual size_t getRuleIndex() const override;


    virtual std::any accept(antlr4::tree::ParseTreeVisitor *visitor) override;
   
  };

  PluginKeywordContext* pluginKeyword();


  // By default the static state used to implement the parser is lazily initialized during the first
  // call to the constructor. You can call this function if you wish to initialize the static state
  // ahead of time.
  static void initialize();

private:
};

