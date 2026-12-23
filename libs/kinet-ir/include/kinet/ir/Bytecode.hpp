#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kinet::frontend { struct LambdaExpr; }

namespace kinet::ir {

inline constexpr uint8_t kStringSlots = 3;

inline constexpr uint8_t kArrFlagArena  = 0x10u;
inline constexpr uint8_t kArrFlagRef    = 0x20u;
inline constexpr uint8_t kArrFlagString = 0x40u;
inline constexpr uint8_t kArrFlagOwned  = 0x80u;
inline constexpr uint8_t kArrSlotsMask  = 0x0Fu;

enum class OpCode : uint8_t {
    Nop = 0,

    LoadI16,
    LoadKI64,
    LoadKF64,
    LoadKStr,
    LoadBool,
    LoadNull,
    Mov,
    MovN,

    StrClone,
    StrFree,
    StrConcat,
    StrLen,
    StrEq,
    ToStrI64,
    ToStrF64,
    ToStrBool,

    NewObjSafe,
    NewObjOwned,
    FreeObj,
    GetField,
    SetField,
    GetFieldStr,
    SetFieldStr,

    NewArr,
    ArrLen,
    ArrGet,
    ArrSet,

    AddI64,
    SubI64,
    MulI64,
    DivI64,
    ModI64,
    PowI64,
    NegI64,

    AddF64,
    SubF64,
    MulF64,
    DivF64,
    ModF64,
    PowF64,
    NegF64,

    BandI64,
    BorI64,
    ShlI64,
    ShrI64,

    I64ToF64,
    F64ToI64,

    CmpEqI64,
    CmpNeI64,
    CmpLtI64,
    CmpLeI64,
    CmpGtI64,
    CmpGeI64,

    CmpEqF64,
    CmpNeF64,
    CmpLtF64,
    CmpLeF64,
    CmpGtF64,
    CmpGeF64,

    NotBool,

    Jmp,
    JmpIfFalse,
    JmpIfTrue,

    Call,
    Ret,

    PrintI64,
    PrintF64,
    PrintBool,
    PrintStr,

    TrapRequire,
    TrapEnsure,

    LoadGlobal,
    SetGlobal,
    HostCall,
    IsInstance,
    IsInstanceWide,
    CallVirtual,
    CloneObj,

    ArenaEnter,
    ArenaExit,
    NewObjArena,
    PromoteArenaObj,
    GcCollect,

    Throw,
    Rethrow,
    TrapExceptional,

    GetBits,
    SetBits,

    PhaseGet,
    PhaseSet,
    PhaseCas,

    CallDyn,

    CallExtern,

    AddI64Imm,
    SubI64Imm,
    CmpLtI64Imm,
    CmpLeI64Imm,

    Count
};

enum class HostFuncId : uint16_t {
    TargetKind = 1,
    TargetGetName = 2,
    TargetMarkCount = 3,
    TargetMarkIndex = 4,
    TargetReportError = 5,
    TargetReportWarning = 6,
    TargetHasMark = 7,

    TargetIsClass = 10,
    TargetIsField = 11,
    TargetIsMethod = 12,
    TargetIsParam = 13,
    TargetIsVar = 14,
    TargetIsStmt = 15,
    TargetIsLockable = 16,
    TargetIsNoGcCapable = 17,
    TargetIsCheckRequireCapable = 18,
    TargetIsAsyncThreadCapable = 19,
    TargetIsClassManageable = 110,

    ContractIsLock = 100,
    ContractSetLock = 101,
    ContractIsNoGc = 102,
    ContractSetNoGc = 103,
    ContractIsCheckRequired = 104,
    ContractSetCheckRequired = 105,
    ContractIsAsyncThreadApplicate = 106,
    ContractSetAsyncThreadApplicate = 107,
    ContractIsClassManage = 108,
    ContractSetClassManage = 109,

    ClassFqn = 20,
    ClassNamespace = 21,
    ClassIsContract = 22,
    ClassIsEnum = 23,
    ClassIsFrame = 24,
    ClassIsSealed = 25,
    ClassIsAbstract = 26,
    ClassIsLock = 27,
    ClassIsNoGc = 28,
    ClassIsCheckRequired = 29,
    ClassFieldCount = 30,
    ClassMethodCount = 31,
    ClassHasField = 32,
    ClassHasMethod = 33,
    ClassSetNoGc = 34,
    ClassSetLock = 35,
    ClassSetCheckRequired = 36,
    ClassIsPacked = 37,
    ClassSetPacked = 38,
    ClassGetFields = 39,
    ClassGetMethods = 49,
    ClassAddGetter = 120,
    ClassAddSetter = 121,
    ClassAddMethod = 122,
    ClassAddField = 123,

    FieldOwnerClass = 40,
    FieldTypeName = 41,
    FieldIsLock = 42,
    FieldIsEmbody = 43,
    FieldIsClassManage = 44,
    FieldHasInitializer = 45,
    FieldSetLock = 46,
    FieldSetClassManage = 47,

    MethodOwnerClass = 50,
    MethodReturnTypeName = 51,
    MethodUnifier = 52,
    MethodParamCount = 53,
    MethodIsLock = 54,
    MethodIsEmbody = 55,
    MethodIsClassManage = 56,
    MethodIsNoGc = 57,
    MethodIsAsync = 58,
    MethodIsConstructor = 59,
    MethodIsDestructor = 60,
    MethodIsAsyncThreadApplicate = 61,
    MethodSetNoGc = 62,
    MethodSetLock = 63,
    MethodSetAsyncThreadApplicate = 64,
    MethodIsAutoProviding = 65,
    MethodSetAutoProviding = 66,
    MethodSetClassManage = 67,
    MethodGetParams = 68,
    MethodAddRequire = 124,
    MethodAddEnsure = 125,
    MethodPrependBody = 126,
    MethodAppendBody = 127,

    ParamOwnerMethod = 70,
    ParamTypeName = 71,
    ParamIsLock = 72,
    ParamHasDefault = 73,
    ParamIsAsyncThreadApplicate = 74,
    ParamSetLock = 75,
    ParamSetAsyncThreadApplicate = 76,

    VarTypeName = 80,
    VarIsLock = 81,
    VarIsCheckRequired = 82,
    VarIsUsed = 83,
    VarSetLock = 84,
    VarSetCheckRequired = 85,

    StmtIsLoop = 90,
    StmtIsFullSplit = 91,
    StmtSetFullSplit = 92,
    MethodIsAllowInfinite = 93,
    MethodSetAllowInfinite = 94,
    StmtIsAllowInfinite = 95,
    StmtSetAllowInfinite = 96,

    ProjectClassCount = 130,
    ProjectGetClasses = 131,
    ProjectClassesWithMark = 132,
    ProjectFindClass = 133,
    ProjectClassesWithMarkClass = 134,
    ProjectSubtypesOf = 135,
    ProjectClassBuilder = 136,
    ProjectFrameBuilder = 137,
    ProjectContractBuilder = 138,
    ProjectLambdaContractBuilder = 139,
    ProjectTemplateBuilder = 140,
    ProjectEnumBuilder = 141,

    StringCapitalize = 150,
    TargetHasMarkClass = 151,
    TargetGetMarkStr = 152,
    TargetGetMarkClass = 153,
    TargetGetMarks = 154,
    TargetGetMarksClass = 155,

    TypeAccess = 160,
    TypeConstructors = 161,
    TypeParents = 162,
    TypeContracts = 163,
    TypeGetField = 164,
    TypeGetMethod = 165,
    TypeGetMethods = 166,
    TypeIsPrimitive = 167,
    TypeSizeOf = 168,
    ClassAsClass = 169,

    ClassNullable = 170,
    ClassArray = 171,
    ClassExceptional = 172,
    ClassExact = 173,
    ClassOr = 174,
    ClassAtPhase = 175,
    ClassIsNullable = 176,
    ClassIsArray = 177,
    ClassIsExceptional = 178,
    ClassIsExact = 179,
    ClassIsUnion = 180,
    ClassIsTuple = 181,
    ClassIsPhased = 182,
    ClassInnerType = 183,
    ClassElementTypes = 184,
    ClassEquals = 185,
    TypesTuple = 186,
    TypesBit = 187,
    TypesSbit = 188,

    FieldOwnerClassObj = 190,
    FieldTypeObj = 191,
    FieldAccess = 192,
    FieldMemoryColor = 193,
    FieldIsChain = 194,

    MethodOwnerClassObj = 200,
    MethodReturnTypeObj = 201,
    MethodAccess = 202,
    MethodIsLazy = 203,

    ParamTypeObj = 210,
    ParamMemoryColor = 211,
    ParamIsLink = 212,
    ParamIsProvided = 213,

    VarTypeObj = 220,

    ClassSetSealed = 230,
    ClassSetAccess = 231,
    ClassSetMemoryColor = 232,
    ClassAddMarkClass = 233,
    ClassAddMarkStr = 234,
    ClassRemoveField = 235,
    ClassRemoveMethodStr = 236,
    ClassRemoveMethodHandle = 237,
    ClassAddContract = 238,
    ClassAddParent = 239,
    ClassMethodBuilder = 240,
    ClassFieldBuilder = 241,
    ClassConstructorBuilder = 242,
    ClassDestructorBuilder = 243,
    ClassRegister = 244,

    FieldSetAccess = 250,
    FieldSetMemoryColor = 251,
    FieldSetType = 252,
    FieldSetInitializer = 253,
    FieldAddMarkClass = 254,
    FieldSelect = 255,
    FieldSelectZero = 256,
    FieldRegister = 257,
    FieldSet = 258,
    FieldSetZero = 259,

    MethodSetAccess = 260,
    MethodSetUnifier = 261,
    MethodSetReturnType = 262,
    MethodAppendArgs = 263,
    MethodAddArg = 264,
    MethodAddDefer = 265,
    MethodReplaceBody = 266,
    MethodRegister = 267,

    ParamSelect = 270,
    ParamSelectZero = 271,
    ParamSet = 272,
    ParamSetZero = 273,

    ArgBuilderCreate = 280,
    ArgBuilderOfClass = 281,
    ArgBuilderOfClassName = 282,
    ArgBuilderSetType = 283,
    ArgBuilderSetName = 284,
    ArgBuilderSetDefaultValue = 285,
    ArgBuilderSetLock = 286,
    ArgBuilderSetLink = 287,
    ArgBuilderSetCopy = 288,
    ArgBuilderSetProvided = 289,
    ArgBuilderSetMemoryColor = 290,
    ArgBuilderAddMark = 291,
    ArgBuilderBuild = 292,
    ArgGetName = 293,
    ArgGetType = 294,
    ArgIsLock = 295,
    ArgIsLink = 296,
    ArgIsProvided = 297,
    ArgHasDefault = 298,
    ArgMemoryColor = 299,
    ArgSelect = 300,
    ArgSelectZero = 301,
    ArgSet = 302,
    ArgSetZero = 303,

    MethodBuilderSetName = 310,
    MethodBuilderSetAccess = 311,
    MethodBuilderSetReturnType = 312,
    MethodBuilderSetUnifier = 313,
    MethodBuilderSetNoGc = 314,
    MethodBuilderSetLock = 315,
    MethodBuilderSetClassManage = 316,
    MethodBuilderSetLazy = 317,
    MethodBuilderSetAsync = 318,
    MethodBuilderSetEmbody = 319,
    MethodBuilderSetAutoProviding = 320,
    MethodBuilderSetOverrideFor = 321,
    MethodBuilderRequirePhases = 322,
    MethodBuilderAppendArgs = 323,
    MethodBuilderAddArg = 324,
    MethodBuilderAddRequire = 325,
    MethodBuilderAddEnsure = 326,
    MethodBuilderAddDefer = 327,
    MethodBuilderAddMark = 328,
    MethodBuilderBody = 329,
    MethodBuilderBuild = 330,

    FieldBuilderSetName = 340,
    FieldBuilderSetType = 341,
    FieldBuilderSetAccess = 342,
    FieldBuilderSetMemoryColor = 343,
    FieldBuilderSetLock = 344,
    FieldBuilderSetEmbody = 345,
    FieldBuilderSetClassManage = 346,
    FieldBuilderSetInitializer = 347,
    FieldBuilderAliasTo = 348,
    FieldBuilderAddMark = 349,
    FieldBuilderBuild = 350,

    CtorBuilderSetAccess = 360,
    CtorBuilderSetUnifier = 361,
    CtorBuilderSetNoGc = 362,
    CtorBuilderSetClassManage = 363,
    CtorBuilderAppendArgs = 364,
    CtorBuilderAddArg = 365,
    CtorBuilderAddRequire = 366,
    CtorBuilderConstructBase = 367,
    CtorBuilderConstructBaseArgs = 368,
    CtorBuilderBody = 369,
    CtorBuilderBuild = 370,
    DtorBuilderSetNoGc = 371,
    DtorBuilderBody = 372,
    DtorBuilderBuild = 373,

    ClassBuilderSetName = 380,
    ClassBuilderSetNamespace = 381,
    ClassBuilderSetAccess = 382,
    ClassBuilderSetMemoryColor = 383,
    ClassBuilderSetSealed = 384,
    ClassBuilderSetLock = 385,
    ClassBuilderSetNoGc = 386,
    ClassBuilderSetPacked = 387,
    ClassBuilderAddParent = 388,
    ClassBuilderAddContract = 389,
    ClassBuilderAddMark = 390,
    ClassBuilderAddEnumEntry = 391,
    ClassBuilderAddField = 392,
    ClassBuilderAddMethod = 393,
    ClassBuilderBuild = 394,

    ArgBuilderAddMarkObj = 409,
    MethodBuilderAddMarkObj = 410,
    FieldBuilderAddMarkObj = 411,
    ClassBuilderAddMarkObj = 412,
    ClassAddMarkObj = 413,
    FieldAddMarkObj = 414,

    CreateCodeTemplate = 400,

    OnceLockEnter = 420,
    OnceLockExit = 421,

    AtomicIntNew = 430,
    AtomicIntGet = 431,
    AtomicIntSet = 432,
    AtomicIntAdd = 433,
    AtomicIntSub = 434,
    AtomicIntCas = 435,

    AtomicBoolNew = 440,
    AtomicBoolGet = 441,
    AtomicBoolSet = 442,
    AtomicBoolCas = 443,

    SharedNew = 450,
    SharedClone = 451,
    SharedGet = 452,
    SharedRefCount = 453,
    SharedFree = 454,
    SharedRetain = 455,

    ChannelNew = 460,
    ChannelSend = 461,
    ChannelReceive = 462,
    ChannelTryReceive = 463,
    ChannelClose = 464,
    ChannelIsClosed = 465,
    ChannelSize = 466,
    ChannelFree = 467,
    ChannelRetain = 468,

    ThreadStart = 470,
    ThreadJoin = 471,
    ThreadIsRunning = 472,
    ThreadYield = 473,
    ThreadSleep = 474,
    ThreadSpawnNoGc = 475,
    ThreadFree = 476,

    TasksScopeRun = 480,
    TaskScopeSpawn = 481,

    AsyncSpawn = 490,
    IncomingWait = 491,
    IncomingIsReady = 492,
    IncomingFree = 493,
    IncomingRetain = 494,
    IncomingNew = 495,
    IncomingCompleted = 496,
    IncomingFailed = 497,
    IncomingComplete = 498,
    IncomingFail = 499,
    IncomingIsFailed = 900,
    IncomingThen = 901,
    IncomingThenAccept = 902,
    IncomingCatchError = 903,
    IncomingAllOf = 904,
    IncomingAnyOf = 905,
    IncomingSupplyAsync = 906,
    AsyncSpawnOnPool = 907,

    ThreadPoolNew = 910,
    ThreadPoolSubmit = 911,
    ThreadPoolShutdown = 912,
    ThreadPoolSize = 913,
    ThreadPoolFree = 914,

    IncomingThenCompose = 915,
    IncomingWaitTimeout = 916,
    IncomingOrTimeout = 917,
    IncomingCancel = 918,
    IncomingIsCancelled = 919,
    IncomingWhenComplete = 920,
    IncomingHandle = 921,
    IncomingThenCombine = 922,
    IncomingRunAsync = 923,
    PackedToBytes = 924,
    PackedFromBytes = 925,

    TypesClassesWithMark = 500,
    ClassFieldsWithMark = 501,
    ClassMethodsWithMark = 502,
    ClassNewInstance = 503,
    FieldGetValue = 504,
    FieldSetValue = 505,
    MethodNewInstance = 506,
    MethodInvoke = 507,
    FieldGetString = 508,
    FieldSetString = 509,
    MethodInvokeStr = 517,
    TypesForName = 518,
    ClassOfValue = 519,

    RawPtrAlloc = 510,
    RawPtrFree = 511,
    RawPtrRead = 512,
    RawPtrWrite = 513,
    RawPtrOffset = 514,
    RawPtrIsNull = 515,
    RawPtrAddress = 516,

    FileNew = 520,
    FileFree = 521,
    FilePath = 522,
    FileExists = 523,
    FileSize = 524,
    FileReadAll = 525,
    FileWrite = 526,
    FileAppend = 527,
    FileRemove = 528,
    FileOpenReader = 529,
    FileOpenWriter = 530,
    FileReaderRead = 531,
    FileReaderReadAll = 532,
    FileReaderClose = 533,
    FileWriterWrite = 534,
    FileWriterAppend = 535,
    FileWriterFlush = 536,
    FileWriterClose = 537,

    HttpClientNew = 540,
    HttpClientRequest = 541,
    HttpClientClose = 542,
    HttpResponseStatus = 543,
    HttpResponseBody = 544,
    HttpResponseHeader = 545,
    HttpResponseFree = 546,
    HttpServerNew = 547,
    HttpServerPort = 548,
    HttpServerRoute = 549,
    HttpServerRegisterController = 550,
    HttpServerStart = 551,
    HttpServerStop = 552,
    HttpContextMethod = 553,
    HttpContextPath = 554,
    HttpContextBody = 555,
    HttpContextHeader = 556,
    HttpContextQuery = 557,
    HttpContextParam = 558,
    HttpContextStatus = 559,
    HttpContextSetHeader = 560,
    HttpContextText = 561,
    HttpContextJson = 562,
    HttpContextSend = 563,
    HttpContextFree = 564,

    ConsoleRead = 570,
    ConsoleReadLine = 571,
    ConsoleReadInt = 572,
    ConsoleReadLong = 573,
    ConsoleReadDouble = 574,
    ConsoleReadBool = 575,
    PrintWriterNew = 576,
    PrintWriterPrint = 577,
    PrintWriterPrintln = 578,
    PrintWriterFlush = 579,
    PrintWriterClose = 580,
    ScannerNew = 581,
    ScannerHasNext = 582,
    ScannerNext = 583,
    ScannerNextLine = 584,
    ScannerNextInt = 585,
    ScannerNextLong = 586,
    ScannerNextDouble = 587,
    ScannerNextBool = 588,
    ScannerClose = 589,
    MathAbs = 590,
    MathAbsDouble = 591,
    MathMin = 592,
    MathMax = 593,
    MathSqrt = 594,
    MathPow = 595,
    MathFloor = 596,
    MathCeil = 597,
    MathRound = 598,
    MathSin = 599,
    MathCos = 600,
    TimeNowMillis = 601,
    TimeNowNanos = 602,
    TimeSleepMillis = 603,
    JsonIsValid = 604,
    JsonGetString = 605,
    JsonGetInt = 606,
    JsonGetBool = 607,
    JsonEscape = 608,
    ListNew = 610,
    ListFree = 611,
    ListAdd = 612,
    ListGet = 613,
    ListSet = 614,
    ListRemoveAt = 615,
    ListSize = 616,
    ListIsEmpty = 617,
    ListContains = 618,
    ListClear = 619,
    SetNew = 620,
    SetFree = 621,
    SetAdd = 622,
    SetRemove = 623,
    SetContains = 624,
    SetSize = 625,
    SetIsEmpty = 626,
    SetClear = 627,
    MapNew = 630,
    MapFree = 631,
    MapPut = 632,
    MapGet = 633,
    MapGetOrDefault = 634,
    MapContainsKey = 635,
    MapRemove = 636,
    MapSize = 637,
    MapIsEmpty = 638,
    MapClear = 639,

    StringCharAt = 640,
    StringCharCodeAt = 641,
    StringSubstring = 642,
    StringIndexOf = 643,
    StringStartsWith = 644,
    StringEndsWith = 645,
    StringTrim = 646,
    StringToLower = 647,
    StringToUpper = 648,
    StringIsEmpty = 649,
    MathCbrt = 650,
    MathExp = 651,
    MathLog = 652,
    MathLog10 = 653,
    MathLog2 = 654,
    MathTan = 655,
    MathAsin = 656,
    MathAcos = 657,
    MathAtan = 658,
    MathAtan2 = 659,
    MathHypot = 660,
    MathRandom = 661,
    StringIsBlank = 662,
    StringContains = 663,
    StringLastIndexOf = 664,
    StringEqualsIgnoreCase = 665,
    StringReplace = 666,
    StringRepeat = 667,
    StringSplit = 668,
    QueueOffer = 670,
    QueuePoll = 671,
    QueuePeek = 672,

    DbOpenSqlite = 700,
    DbOpenUrl = 701,
    DbConnIsOpen = 702,
    DbConnExecute = 703,
    DbConnQuery = 704,
    DbConnPrepare = 705,
    DbConnBeginTx = 706,
    DbConnLastInsertId = 707,
    DbConnChanges = 708,
    DbConnClose = 709,

    DbStmtBindInt = 710,
    DbStmtBindLong = 711,
    DbStmtBindDouble = 712,
    DbStmtBindBool = 713,
    DbStmtBindString = 714,
    DbStmtBindNull = 715,
    DbStmtClearBindings = 716,
    DbStmtExecuteUpdate = 717,

    PlatformQuery = 750,
    PlatformEnv = 751,

    DbOpenPostgres = 741,
    DbTxSavepoint = 742,
    DbTxRollbackTo = 743,
    DbTxReleaseSavepoint = 744,
    DbOpenSqliteWal = 745,

    CryptoSha1 = 760,
    CryptoSha1Base64 = 761,
    CryptoSha256 = 762,
    CryptoSha512 = 763,
    CryptoHmacSha256 = 764,
    CryptoPbkdf2Sha256 = 765,
    CryptoBcryptHash = 766,
    CryptoBcryptVerify = 767,
    CryptoRandomHex = 768,
    CryptoConstTimeEq = 769,
    Base64Encode = 770,
    Base64Decode = 771,
    Base64UrlEncode = 772,
    Base64UrlDecode = 773,

    TcpConnect = 780,
    TcpSend = 781,
    TcpRecv = 782,
    TcpIsOpen = 783,
    TcpClose = 784,
    TcpSendBytes = 785,
    TcpRecvBytes = 786,
    DbStmtExecuteQuery = 718,
    DbStmtReset = 719,
    DbStmtClose = 720,

    DbResultNext = 721,
    DbResultColCount = 722,
    DbResultColName = 723,
    DbResultIsNullIdx = 724,
    DbResultIsNullName = 725,
    DbResultGetIntIdx = 726,
    DbResultGetIntName = 727,
    DbResultGetLongIdx = 728,
    DbResultGetLongName = 729,
    DbResultGetDoubleIdx = 730,
    DbResultGetDoubleName = 731,
    DbResultGetBoolIdx = 732,
    DbResultGetBoolName = 733,
    DbResultGetStringIdx = 734,
    DbResultGetStringName = 735,
    DbResultClose = 736,

    DbTxCommit = 737,
    DbTxRollback = 738,
    DbTxClose = 739,
    DbOpenMysql = 740,
    ClassNewPrototype = 686,
    ValueHashCode = 675,
    ObjectDefaultToString = 800,
    StringCompare = 801,
    TimeEpochToParts = 802,
    TimePartsToEpoch = 803,
    TimeLocalOffsetSec = 804,
    ProcessExec = 805,
    ProcessRun = 806,
    ProcessEnvGet = 807,
    ProcessEnvSet = 808,
    ProcessCwd = 809,
    ProcessSetCwd = 810,
    ProcessPid = 811,
    ProcessExit = 812,
    RegexIsValid = 813,
    RegexMatches = 814,
    RegexContains = 815,
    RegexFind = 816,
    RegexFindAll = 817,
    RegexReplace = 818,
    RegexSplit = 819,
    KarNew = 820,
    KarOpen = 821,
    KarAddText = 822,
    KarAddFile = 823,
    KarHasEntry = 824,
    KarReadText = 825,
    KarRemoveEntry = 826,
    KarEntries = 827,
    KarSave = 828,
    KarExtract = 829,
    KarClose = 830,
    ArchiveRun = 831,
    PluginLoadKar = 832,
    PluginListKars = 833,
    MutexNew = 680,
    MutexAcquire = 681,
    MutexRelease = 682,
    MutexTryAcquire = 683,
    MutexFree = 684,
    ArrayCopy = 685
};

constexpr uint32_t encodeABC(OpCode op, uint8_t a, uint8_t b = 0, uint8_t c = 0) noexcept {
    return static_cast<uint32_t>(op) |
           (static_cast<uint32_t>(a) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(c) << 24);
}

constexpr uint32_t encodeABx(OpCode op, uint8_t a, uint16_t bx) noexcept {
    return static_cast<uint32_t>(op) |
           (static_cast<uint32_t>(a) << 8) |
           (static_cast<uint32_t>(bx) << 16);
}

constexpr uint32_t encodeAsBx(OpCode op, uint8_t a, int16_t sbx) noexcept {
    return encodeABx(op, a, static_cast<uint16_t>(sbx));
}

constexpr OpCode decodeOp(uint32_t inst) noexcept { return static_cast<OpCode>(inst & 0xFFu); }
constexpr uint8_t decodeA(uint32_t inst) noexcept { return static_cast<uint8_t>((inst >> 8) & 0xFFu); }
constexpr uint8_t decodeB(uint32_t inst) noexcept { return static_cast<uint8_t>((inst >> 16) & 0xFFu); }
constexpr uint8_t decodeC(uint32_t inst) noexcept { return static_cast<uint8_t>((inst >> 24) & 0xFFu); }
constexpr uint16_t decodeBx(uint32_t inst) noexcept { return static_cast<uint16_t>(inst >> 16); }
constexpr int16_t decodeSBx(uint32_t inst) noexcept { return static_cast<int16_t>(static_cast<uint16_t>(inst >> 16)); }

struct ConstantPool {
    std::vector<int64_t> ints{};
    std::vector<double> floats{};
    std::vector<std::string> strings{};
    std::unordered_map<int64_t, uint16_t> intDedup{};
    std::unordered_map<uint64_t, uint16_t> floatDedup{};
    std::unordered_map<std::string, uint16_t> stringDedup{};

    uint16_t addInt(int64_t value) {
        if (auto it = intDedup.find(value); it != intDedup.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint16_t>(ints.size());
        intDedup.emplace(value, idx);
        ints.push_back(value);
        return idx;
    }

    uint16_t addFloat(double value) {
        const uint64_t bits = std::bit_cast<uint64_t>(value);
        if (auto it = floatDedup.find(bits); it != floatDedup.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint16_t>(floats.size());
        floatDedup.emplace(bits, idx);
        floats.push_back(value);
        return idx;
    }

    uint16_t addString(std::string value) {
        if (auto it = stringDedup.find(value); it != stringDedup.end()) {
            return it->second;
        }
        const auto idx = static_cast<uint16_t>(strings.size());
        stringDedup.emplace(value, idx);
        strings.push_back(std::move(value));
        return idx;
    }
};

struct BitFieldDesc {
    uint16_t bitOffset = 0;
    uint8_t bitWidth = 0;
    bool isSigned = false;
};

struct UnionFieldSlot {
    uint16_t tagOffset = 0;
    std::vector<uint32_t> refTags{};
    bool hasString = false;
};

struct ClassMetadata {
    std::string name{};
    uint32_t typeId = 0;
    uint16_t totalSlots = 0;
    bool isPacked = false;
    bool isContract = false;
    bool isAbstract = false;
    uint32_t packedByteSize = 0;
    uint64_t refFieldMask = 0;
    std::vector<BitFieldDesc> bitFields{};
    std::vector<UnionFieldSlot> unionFieldSlots{};
    std::vector<uint16_t> stringFieldOffsets{};
    std::vector<uint16_t> refFieldOffsets{};
    std::vector<uint16_t> baseClassIndices{};
    std::vector<uint16_t> vtable{};
    uint16_t zeroArgCtorFuncIdx = 0xFFFFu;
    std::vector<uint16_t> ctorFuncIndices{};
};

struct ExceptionHandler {
    uint32_t tryStart = 0;
    uint32_t tryEnd = 0;
    uint32_t handlerIp = 0;
    uint8_t errReg = 0;
    bool isUnwind = false;
    uint16_t arenaDepth = 0;
};

struct UnionRefSlot {
    uint8_t tagReg = 0;
    std::vector<uint32_t> refTags{};
};

struct FunctionChunk {
    std::string name{};
    uint8_t paramSlots = 0;
    uint8_t returnSlots = 0;
    uint8_t maxRegs = 0;
    bool isNoGc = false;
    int8_t entryArgSlot = -1;
    std::vector<uint32_t> code{};
    std::vector<uint32_t> lines{};
    std::vector<uint8_t> refRegSlots{};
    std::vector<UnionRefSlot> unionRegSlots{};
    std::vector<ExceptionHandler> exceptionHandlers{};
};

struct PhaseCasSpec {
    uint32_t expectedMask = 0;
    uint16_t targetPhase = 0;
};

struct IrTransparentHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
    size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
    size_t operator()(const char* s) const noexcept { return std::hash<std::string_view>{}(s); }
};

struct CodeTemplateCapture {
    std::string name{};
    uint32_t typeId = 0;
    bool isString = false;
    bool isFloat = false;
    bool isHandle = false;
};

struct CodeTemplateDesc {
    const frontend::LambdaExpr* lambda = nullptr;
    std::vector<CodeTemplateCapture> captures{};
};

struct ReflectMarkFieldVal {
    uint16_t slotOffset = 0;
    uint8_t kind = 0;
    uint64_t rawVal = 0;
    std::string strVal{};
};

struct ReflectMarkEntry {
    std::string kebabName{};
    uint16_t markClassIdx = 0xFFFFu;
    uint32_t markTypeIdx = 0;
    bool isRuntime = false;
    std::vector<ReflectMarkFieldVal> fields{};
};

struct ReflectParamEntry {
    std::string name{};
    uint32_t typeIdx = 0;
    std::string typeName{};
    uint8_t memoryColor = 1;
    bool isLock = false;
    bool isLink = false;
    bool isProvided = false;
    bool hasDefault = false;
    std::vector<ReflectMarkEntry> marks{};
};

struct ReflectFieldEntry {
    std::string name{};
    uint32_t ownerTypeIdx = 0;
    uint32_t typeIdx = 0;
    std::string typeName{};
    uint8_t access = 0;
    uint8_t memoryColor = 1;
    bool isLock = false;
    bool isEmbody = false;
    bool isClassManage = false;
    bool isChain = false;
    bool hasInitializer = false;
    uint16_t slotOffset = 0;
    uint8_t slotWidth = 1;
    std::vector<ReflectMarkEntry> marks{};
};

struct ReflectMethodEntry {
    std::string name{};
    uint32_t ownerTypeIdx = 0;
    uint32_t returnTypeIdx = 0;
    std::string returnTypeName{};
    uint8_t access = 0;
    std::string unifier = "0";
    std::vector<uint32_t> paramIndices{};
    bool isLock = false;
    bool isEmbody = false;
    bool isClassManage = false;
    bool isNoGc = false;
    bool isAsync = false;
    bool isLazy = false;
    bool isConstructor = false;
    bool isDestructor = false;
    uint16_t funcIdx = 0xFFFFu;
    uint16_t vtableSlot = 0xFFFFu;
    std::vector<ReflectMarkEntry> marks{};
};

struct ReflectTypeEntry {
    std::string name{};
    std::string fqn{};
    std::string namespaceName{};
    uint8_t access = 0;
    uint8_t kind = 0;
    uint32_t innerTypeIdx = 0;
    std::vector<uint32_t> elementTypeIndices{};
    uint8_t bitWidth = 0;
    bool isSigned = false;
    std::vector<std::string> phaseNames{};
    uint16_t classIdx = 0xFFFFu;
    bool isFrame = false;
    bool isContract = false;
    bool isEnum = false;
    bool isSealed = false;
    bool isAbstract = false;
    bool isPacked = false;
    bool isLock = false;
    bool isNoGc = false;
    bool isPrimitive = false;
    int32_t sizeOfBytes = 0;
    std::vector<uint32_t> fieldIndices{};
    std::vector<uint32_t> methodIndices{};
    std::vector<uint32_t> constructorIndices{};
    std::vector<uint32_t> parentTypeIndices{};
    std::vector<uint32_t> contractTypeIndices{};
    std::vector<ReflectMarkEntry> marks{};
};

struct RuntimeBootstrapEntry {
    uint16_t funcIdx = 0;
    uint64_t targetHandle = 0;
    uint32_t markIndex = 0;
};

enum class FfiType : uint8_t {
    Void = 0,
    I32 = 1,
    I64 = 2,
    F32 = 3,
    F64 = 4,
    Ptr = 5,
    CStr = 6
};

struct ExternFuncEntry {
    std::string symbolName{};
    std::string libPath{};
    uint8_t retType = 0;
    std::vector<uint8_t> paramTypes{};
};

struct BytecodeModule {
    ConstantPool constants{};
    std::vector<ClassMetadata> classes{};
    std::vector<FunctionChunk> functions{};
    std::vector<PhaseCasSpec> phaseSpecs{};
    std::vector<CodeTemplateDesc> codeTemplates{};
    std::vector<ReflectTypeEntry> reflectTypes{};
    std::vector<ReflectFieldEntry> reflectFields{};
    std::vector<ReflectMethodEntry> reflectMethods{};
    std::vector<ReflectParamEntry> reflectParams{};
    std::unordered_map<std::string, uint16_t, IrTransparentHash, std::equal_to<>> funcIndex{};
    std::unordered_map<std::string, uint16_t, IrTransparentHash, std::equal_to<>> vtableKeyToSlot{};
    uint16_t nextVtableSlot = 0;
    uint16_t phaseConflictClassIdx = 0xFFFFu;

    uint16_t getOrCreateVtableSlot(const std::string& key) {
        if (auto it = vtableKeyToSlot.find(key); it != vtableKeyToSlot.end()) return it->second;
        const uint16_t slot = nextVtableSlot++;
        vtableKeyToSlot.emplace(key, slot);
        return slot;
    }
    uint16_t globalSlots = 0;
    std::vector<uint16_t> globalRefSlots{};
    std::optional<uint16_t> initFuncIdx{};
    uint16_t accessEnumGlobalBase = 0xFFFFu;
    uint16_t memoryColorEnumGlobalBase = 0xFFFFu;
    uint16_t deferKindEnumGlobalBase = 0xFFFFu;
    std::vector<RuntimeBootstrapEntry> runtimeBootstrap{};
    std::vector<ExternFuncEntry> externFuncs{};

    const FunctionChunk* findFunction(std::string_view name) const noexcept {
        if (auto it = funcIndex.find(name); it != funcIndex.end()) {
            return &functions[it->second];
        }
        return nullptr;
    }
};

inline std::string resolveEntryPoint(const BytecodeModule& mod,
                                     std::string_view requestedEntry,
                                     bool hasArgs) {
    auto isEntryMethodBase = [](std::string_view fnName, std::string_view requested) -> bool {
        const size_t hashPos = fnName.find('#');
        const std::string_view base = (hashPos == std::string_view::npos) ? fnName : fnName.substr(0, hashPos);
        if (!requested.empty()) {
            return base == requested;
        }
        return base.ends_with("::main") || base.ends_with("::startProgram");
    };
    auto isNonConcreteEntry = [&](std::string_view fnName) -> bool {
        const size_t sep = fnName.find("::");
        if (sep == std::string_view::npos) return false;
        const std::string_view clsName = fnName.substr(0, sep);
        for (const auto& cls : mod.classes) {
            if (cls.name == clsName) {
                return cls.isContract || cls.isAbstract;
            }
        }
        return false;
    };

    if (!requestedEntry.empty()) {
        std::string noArgMatch;
        std::string withArgMatch;
        for (const auto& fn : mod.functions) {
            if (!isEntryMethodBase(fn.name, requestedEntry)) continue;
            if (fn.entryArgSlot >= 0) {
                if (withArgMatch.empty()) withArgMatch = fn.name;
            } else {
                if (noArgMatch.empty()) noArgMatch = fn.name;
            }
        }
        if (hasArgs && !withArgMatch.empty()) return withArgMatch;
        if (!hasArgs && !noArgMatch.empty()) return noArgMatch;
        if (!noArgMatch.empty()) return noArgMatch;
        if (!withArgMatch.empty()) return withArgMatch;
        return std::string(requestedEntry);
    }

    std::string noArgEntry;
    std::string withArgEntry;
    for (const auto& fn : mod.functions) {
        if (!isEntryMethodBase(fn.name, {})) continue;
        if (isNonConcreteEntry(fn.name)) continue;
        if (fn.entryArgSlot >= 0) {
            if (withArgEntry.empty()) withArgEntry = fn.name;
        } else {
            if (noArgEntry.empty()) noArgEntry = fn.name;
        }
    }
    if (hasArgs && !withArgEntry.empty()) return withArgEntry;
    if (!hasArgs && !noArgEntry.empty()) return noArgEntry;
    return !noArgEntry.empty() ? noArgEntry : withArgEntry;
}

inline std::string_view opName(OpCode op) noexcept {
    switch (op) {
        case OpCode::Nop:          return "NOP";
        case OpCode::LoadI16:      return "LOAD_I16";
        case OpCode::LoadKI64:     return "LOAD_K_I64";
        case OpCode::LoadKF64:     return "LOAD_K_F64";
        case OpCode::LoadKStr:     return "LOAD_K_STR";
        case OpCode::LoadBool:     return "LOAD_BOOL";
        case OpCode::LoadNull:     return "LOAD_NULL";
        case OpCode::Mov:          return "MOV";
        case OpCode::MovN:         return "MOV_N";
        case OpCode::StrClone:     return "STR_CLONE";
        case OpCode::StrFree:      return "STR_FREE";
        case OpCode::StrConcat:    return "STR_CONCAT";
        case OpCode::StrLen:       return "STR_LEN";
        case OpCode::StrEq:        return "STR_EQ";
        case OpCode::ToStrI64:     return "TO_STR_I64";
        case OpCode::ToStrF64:     return "TO_STR_F64";
        case OpCode::ToStrBool:    return "TO_STR_BOOL";
        case OpCode::NewObjSafe:   return "NEW_OBJ_SAFE";
        case OpCode::NewObjOwned:  return "NEW_OBJ_OWNED";
        case OpCode::FreeObj:      return "FREE_OBJ";
        case OpCode::GetField:     return "GET_FIELD";
        case OpCode::SetField:     return "SET_FIELD";
        case OpCode::GetFieldStr:  return "GET_FIELD_STR";
        case OpCode::SetFieldStr:  return "SET_FIELD_STR";
        case OpCode::NewArr:       return "NEW_ARR";
        case OpCode::ArrLen:       return "ARR_LEN";
        case OpCode::ArrGet:       return "ARR_GET";
        case OpCode::ArrSet:       return "ARR_SET";
        case OpCode::AddI64:       return "ADD_I64";
        case OpCode::SubI64:       return "SUB_I64";
        case OpCode::MulI64:       return "MUL_I64";
        case OpCode::DivI64:       return "DIV_I64";
        case OpCode::ModI64:       return "MOD_I64";
        case OpCode::PowI64:       return "POW_I64";
        case OpCode::NegI64:       return "NEG_I64";
        case OpCode::AddF64:       return "ADD_F64";
        case OpCode::SubF64:       return "SUB_F64";
        case OpCode::MulF64:       return "MUL_F64";
        case OpCode::DivF64:       return "DIV_F64";
        case OpCode::ModF64:       return "MOD_F64";
        case OpCode::PowF64:       return "POW_F64";
        case OpCode::NegF64:       return "NEG_F64";
        case OpCode::BandI64:      return "BAND_I64";
        case OpCode::BorI64:       return "BOR_I64";
        case OpCode::ShlI64:       return "SHL_I64";
        case OpCode::ShrI64:       return "SHR_I64";
        case OpCode::I64ToF64:     return "I64_TO_F64";
        case OpCode::F64ToI64:     return "F64_TO_I64";
        case OpCode::CmpEqI64:     return "CMP_EQ_I64";
        case OpCode::CmpNeI64:     return "CMP_NE_I64";
        case OpCode::CmpLtI64:     return "CMP_LT_I64";
        case OpCode::CmpLeI64:     return "CMP_LE_I64";
        case OpCode::CmpGtI64:     return "CMP_GT_I64";
        case OpCode::CmpGeI64:     return "CMP_GE_I64";
        case OpCode::CmpEqF64:     return "CMP_EQ_F64";
        case OpCode::CmpNeF64:     return "CMP_NE_F64";
        case OpCode::CmpLtF64:     return "CMP_LT_F64";
        case OpCode::CmpLeF64:     return "CMP_LE_F64";
        case OpCode::CmpGtF64:     return "CMP_GT_F64";
        case OpCode::CmpGeF64:     return "CMP_GE_F64";
        case OpCode::NotBool:      return "NOT_BOOL";
        case OpCode::Jmp:          return "JMP";
        case OpCode::JmpIfFalse:   return "JMP_IF_FALSE";
        case OpCode::JmpIfTrue:    return "JMP_IF_TRUE";
        case OpCode::Call:         return "CALL";
        case OpCode::Ret:          return "RET";
        case OpCode::PrintI64:     return "PRINT_I64";
        case OpCode::PrintF64:     return "PRINT_F64";
        case OpCode::PrintBool:    return "PRINT_BOOL";
        case OpCode::PrintStr:     return "PRINT_STR";
        case OpCode::TrapRequire:  return "TRAP_REQUIRE";
        case OpCode::TrapEnsure:   return "TRAP_ENSURE";
        case OpCode::LoadGlobal:   return "LOAD_GLOBAL";
        case OpCode::SetGlobal:    return "SET_GLOBAL";
        case OpCode::HostCall:     return "HOST_CALL";
        case OpCode::IsInstance:   return "IS_INSTANCE";
        case OpCode::IsInstanceWide: return "IS_INSTANCE_WIDE";
        case OpCode::CallVirtual:  return "CALL_VIRTUAL";
        case OpCode::CloneObj:        return "CLONE_OBJ";
        case OpCode::ArenaEnter:      return "ARENA_ENTER";
        case OpCode::ArenaExit:       return "ARENA_EXIT";
        case OpCode::NewObjArena:     return "NEW_OBJ_ARENA";
        case OpCode::PromoteArenaObj: return "PROMOTE_ARENA";
        case OpCode::GcCollect:       return "GC_COLLECT";
        case OpCode::Throw:           return "THROW";
        case OpCode::Rethrow:         return "RETHROW";
        case OpCode::TrapExceptional: return "TRAP_EX";
        case OpCode::GetBits:         return "GET_BITS";
        case OpCode::SetBits:         return "SET_BITS";
        case OpCode::PhaseGet:        return "PHASE_GET";
        case OpCode::PhaseSet:        return "PHASE_SET";
        case OpCode::PhaseCas:        return "PHASE_CAS";
        case OpCode::CallDyn:         return "CALL_DYN";
        case OpCode::CallExtern:      return "CALL_EXTERN";
        case OpCode::AddI64Imm:       return "ADD_I64_IMM";
        case OpCode::SubI64Imm:       return "SUB_I64_IMM";
        case OpCode::CmpLtI64Imm:     return "CMP_LT_I64_IMM";
        case OpCode::CmpLeI64Imm:     return "CMP_LE_I64_IMM";
        default:                      return "UNKNOWN";
    }
}

inline std::string disassemble(const BytecodeModule& mod) {
    std::ostringstream out;
    for (size_t f = 0; f < mod.functions.size(); ++f) {
        const auto& fn = mod.functions[f];
        out << "func [" << f << "] " << fn.name
            << " (params=" << static_cast<int>(fn.paramSlots)
            << ", ret=" << static_cast<int>(fn.returnSlots)
            << ", regs=" << static_cast<int>(fn.maxRegs) << "):\n";
        for (size_t ip = 0; ip < fn.code.size(); ++ip) {
            const uint32_t inst = fn.code[ip];
            const OpCode op = decodeOp(inst);
            out << "  " << std::setw(4) << std::setfill('0') << ip << ": "
                << std::left << std::setw(14) << std::setfill(' ') << opName(op) << std::right;
            switch (op) {
                case OpCode::LoadI16:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", " << decodeSBx(inst);
                    break;
                case OpCode::LoadKI64:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", kI64[" << decodeBx(inst) << "]";
                    break;
                case OpCode::LoadKF64:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", kF64[" << decodeBx(inst) << "]";
                    break;
                case OpCode::LoadKStr:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", kStr[" << decodeBx(inst) << "]";
                    break;
                case OpCode::LoadGlobal:
                case OpCode::SetGlobal:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", g[" << decodeBx(inst) << "]";
                    break;
                case OpCode::NewObjSafe:
                case OpCode::NewObjOwned:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", cls[" << decodeBx(inst) << "]";
                    break;
                case OpCode::Jmp:
                    out << (static_cast<int>(ip) + 1 + decodeSBx(inst));
                    break;
                case OpCode::JmpIfFalse:
                case OpCode::JmpIfTrue:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", -> "
                        << (static_cast<int>(ip) + 1 + decodeSBx(inst));
                    break;
                case OpCode::Call:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", fn[" << decodeBx(inst) << "]";
                    break;
                case OpCode::HostCall:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", host[" << decodeBx(inst) << "]";
                    break;
                case OpCode::CallVirtual:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", vslot[" << decodeBx(inst) << "]";
                    break;
                case OpCode::CallDyn:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", r" << static_cast<int>(decodeB(inst));
                    break;
                case OpCode::CallExtern:
                    out << "r" << static_cast<int>(decodeA(inst)) << ", ext[" << decodeBx(inst) << "]";
                    break;
                default:
                    out << "r" << static_cast<int>(decodeA(inst))
                        << ", " << static_cast<int>(decodeB(inst))
                        << ", " << static_cast<int>(decodeC(inst));
                    break;
            }
            out << '\n';
        }
    }
    return out.str();
}

}