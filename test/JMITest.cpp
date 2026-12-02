//#include <valarray>
#include <jni.h>
#include <atomic>
#include <iostream>
#include <future>
#include <thread>
#include "jmi.h"
#include "JMITest.h"

#define TEST(expr) do { \
		if (!(expr)) { \
			std::cerr << __LINE__ << " test error: " << #expr << std::endl; \
			exit(1); \
		} \
	} while(false)

using namespace std;
using namespace jmi;

void test_concurrent_method_first_access()
{
	struct GetX : MethodTag { static const char* name() { return "getX"; } };
	struct GetY : MethodTag { static const char* name() { return "getY"; } };
	constexpr int worker_count = 8;
	JObject<JMITestClassTag> base;
	TEST(base.create());
	atomic<int> ready{0};
	atomic<bool> start{false};
	vector<future<bool>> workers;
	workers.reserve(worker_count);
	for (int i = 0; i < worker_count; ++i) {
		workers.emplace_back(async(launch::async, [&] {
			JObject<JMITestClassTag> obj = base;
			ready.fetch_add(1, memory_order_release);
			while (!start.load(memory_order_acquire))
				this_thread::yield();
			const auto x = obj.call<jint, GetX>();
			const auto y = JObject<JMITestClassTag>::callStatic<jfloat, GetY>();
			return x == 0 && y == 168;
		}));
	}
	while (ready.load(memory_order_acquire) != worker_count)
		this_thread::yield();
	start.store(true, memory_order_release);
	for (auto& worker : workers)
		TEST(worker.get());
}

void test_thread_local_error()
{
	struct GetX : MethodTag { static const char* name() { return "getX"; } };
	JObject<JMITestClassTag> obj;
	TEST(obj.create());
	atomic<int> ready{0};
	atomic<bool> start{false};
	auto failed = async(launch::async, [&] {
		ready.fetch_add(1, memory_order_release);
		while (!start.load(memory_order_acquire))
			this_thread::yield();
		const auto value = obj.call<jint>("missingMethod");
		return value == 0 && !obj.error().empty();
	});
	auto succeeded = async(launch::async, [&] {
		ready.fetch_add(1, memory_order_release);
		while (!start.load(memory_order_acquire))
			this_thread::yield();
		const auto value = obj.call<jint, GetX>();
		return value == 0 && obj.error().empty();
	});
	while (ready.load(memory_order_acquire) != 2)
		this_thread::yield();
	start.store(true, memory_order_release);
	TEST(failed.get());
	TEST(succeeded.get());
	TEST(ClassTag::error().empty());

	(void)JObject<JMITestClassTag>::callStatic<jint>("missingStaticMethod");
	TEST(!obj.error().empty());
	(void)JObject<JMITestClassTag>::callStatic<jfloat>("getY");
	TEST(obj.error().empty());

	auto missing = obj.field<jint>("missingField");
	TEST(!obj.error().empty());
	(void)missing.get();
	TEST(!ClassTag::error().empty());
	TEST(obj.set<jint>("missingField", 1));
	TEST(!obj.error().empty());
	TEST((obj.call<jint, GetX>() == 0));
	TEST(obj.error().empty());
}

void test_error_reporting()
{
	// fail() path: context prefix is prepended when there is no pending JNI exception.
	JObject<JMITestClassTag> empty;
	(void)empty.call<jint>("getX");
	TEST(ClassTag::error().find("Failed to call method 'getX'") != string::npos);
	TEST(ClassTag::error().find("Invalid object instance") != string::npos);

	JObject<JMITestClassTag> obj;
	TEST(obj.create());
	// Exception path: pending JNI exception uses the same context pieces.
	(void)obj.call<jint>("noSuchMethod");
	TEST(ClassTag::error().find("Failed to call method 'noSuchMethod'") != string::npos);
	TEST(ClassTag::error().find("Exception") != string::npos);

	// Returning a JObject goes through reset(); success must leave the thread error clear.
	auto self = obj.call<JObject<JMITestClassTag>>("getSelf");
	TEST(!!self);
	TEST(ClassTag::error().empty());

	struct MissingClassTag : ClassTag {
		static constexpr auto name() { return JMISTR("jmi/test/DefinitelyMissingClass"); }
	};
	JObject<MissingClassTag> missing_class;
	TEST(!missing_class.create());
	TEST(ClassTag::error().find("Failed to create class") != string::npos);
	TEST(ClassTag::error().find("DefinitelyMissingClass") != string::npos);

	auto missing_field = obj.field<jint>("noSuchField");
	TEST(!ClassTag::error().empty());
	(void)missing_field.get();
	TEST(ClassTag::error().find("Failed to access field") != string::npos);
	TEST(ClassTag::error().find("Invalid field ID") != string::npos);

	// Nested set_thread_error must survive an outer ErrorRecorder that neither sees an
	// exception nor gets fail() — the case that wiped reset/NewGlobalRef failures before.
	{
		detail::ErrorRecorder checker(nullptr, "Outer call context.");
		detail::set_thread_error("nested reset failure");
	}
	TEST(ClassTag::error() == "nested reset failure");

	// fail() still wins over a nested error when there is no pending exception.
	{
		detail::ErrorRecorder checker(nullptr, "Failed to call method '", "m", "' with signature '", "()V", ".");
		detail::set_thread_error("nested reset failure");
		checker.fail("Invalid object instance");
	}
	TEST(ClassTag::error().find("Failed to call method 'm'") != string::npos);
	TEST(ClassTag::error().find("Invalid object instance") != string::npos);
	TEST(ClassTag::error().find("nested reset failure") == string::npos);

	// Pending JNI exception wins over both nested error and fail().
	{
		JNIEnv* env = getEnv();
		detail::ErrorRecorder checker(env, "Failed to call method '", "m", "' with signature '", "()V", ".");
		detail::set_thread_error("nested reset failure");
		checker.fail("should be ignored");
		(void)env->FindClass("jmi/test/AnotherMissingClass");
	}
	TEST(ClassTag::error().find("Failed to call method 'm'") != string::npos);
	TEST(ClassTag::error().find("Exception") != string::npos);
	TEST(ClassTag::error().find("nested reset failure") == string::npos);
	TEST(ClassTag::error().find("should be ignored") == string::npos);
}

void test_concurrent_static_field_first_access()
{
	struct Y : FieldTag { static const char* name() { return "y"; } };
	struct SStr : FieldTag { static const char* name() { return "sstr"; } };
	constexpr int worker_count = 8;
	atomic<int> ready{0};
	atomic<bool> start{false};
	vector<future<bool>> workers;
	workers.reserve(worker_count);
	for (int i = 0; i < worker_count; ++i) {
		workers.emplace_back(async(launch::async, [&] {
			ready.fetch_add(1, memory_order_release);
			while (!start.load(memory_order_acquire))
				this_thread::yield();
			if (!JObject<JMITestClassTag>::setStatic<Y>(jfloat{168}))
				return false;
			const auto y = JObject<JMITestClassTag>::getStatic<Y, jfloat>();
			const auto sstr = JObject<JMITestClassTag>::staticField<SStr, string>().get();
			return y == 168 && sstr == "static text";
		}));
	}
	while (ready.load(memory_order_acquire) != worker_count)
		this_thread::yield();
	start.store(true, memory_order_release);
	for (auto& worker : workers)
		TEST(worker.get());
}

void JMITestCached::resetStatic()
{
	static constexpr auto MethodName = __func__; //MUST use __func__. msvc __FUNCTION__ contains class name
	struct ResetStatic : MethodTag { static const char* name() {return MethodName;}};
	callStatic<ResetStatic>();
}

void JMITestCached::setX(jint v)
{
	static constexpr auto MethodName = __func__;
	struct SetX : MethodTag { static const char* name() {return MethodName;}};
	call<SetX>(v);
}

jint JMITestCached::getX() const
{
	static constexpr auto MethodName = __func__;
	struct GetX : MethodTag { static const char* name() {return MethodName;}};
	return call<jint, GetX>();
}

void JMITestCached::setY(jfloat v)
{
	struct Set : MethodTag { static const char* name() {return "setY";}};
	callStatic<Set>(v);
}

jfloat JMITestCached::getY()
{
	struct Get : MethodTag { static const char* name() {return "getY";}};
	return callStatic<jfloat, Get>();
}

void JMITestCached::setStr(const char* v)
{
	struct Set : MethodTag { static const char* name() {return "setStr";}};
	call<Set>(v);
}

std::string JMITestCached::getStr() const
{
	struct Get : MethodTag { static const char* name() {return "getStr";}};
	return call<std::string, Get>();
}

void JMITestCached::getSStr(std::array<std::string,1>& v)
{
	struct Get : MethodTag { static const char* name() {return "getSStr";}};
	return callStatic<Get>(std::ref(v));
}

std::string JMITestCached::getSub(jint beginIndex, jint endIndex, std::string s)
{
	struct Get : MethodTag { static const char* name() {return "getSub";}};
	return callStatic<std::string, Get>(beginIndex, endIndex, s);
}

std::string JMITestCached::sub(jint beginIndex, jint endIndex) const
{
	struct Get : MethodTag { static const char* name() {return "sub";}};
	return call<std::string, Get>(beginIndex, endIndex);
}

std::vector<std::string> JMITestCached::getStrArray() const
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	return call<std::vector<std::string>, Get>();
}

std::vector<std::string> JMITestCached::getStrArrayS()
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	return callStatic<std::vector<std::string>, Get>();
}

std::valarray<jint> JMITestCached::getIntArray() const
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	return call<std::valarray<jint>, Get>();
}

void JMITestCached::getIntArrayAsParam(jint v[2]) const
{
	// now v is jint*
	//jint (&out)[2] = reinterpret_cast<jint(&)[2]>(v);
	jint out[2];
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	call<Get>(std::ref(out));
	v[0] = out[0];
	v[1] = out[1];
}

void JMITestCached::getIntArrayAsParam(std::array<jint, 2>& v) const
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	call<Get>(std::ref(v));
}

JMITestCached JMITestCached::getSelf() const
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	return call<JMITestCached, Get>();
}

void JMITestCached::getSelfArray(array<JMITestCached,2> &v) const
{
	static constexpr auto MethodName = __func__;
	struct Get : MethodTag { static const char* name() {return MethodName;}};
	return call<Get>(std::ref(v));
}


void JMITestUncached::resetStatic()
{
	JObject<JMITestClassTag>::callStatic(__func__);
}

void JMITestUncached::setX(jint v)
{
	obj.call(__func__, v);
}

jint JMITestUncached::getX() const
{
	return obj.call<jint>(__func__);
}

void JMITestUncached::setY(jfloat v)
{
	JObject<JMITestClassTag>::callStatic(__func__, v);
}

jfloat JMITestUncached::getY()
{
	return JObject<JMITestClassTag>::callStatic<jfloat>("getY");
}

void JMITestUncached::setStr(const string& v)
{
	obj.call("setStr", v);
}


std::string JMITestUncached::getSub(jint beginIndex, jint endIndex, std::string s)
{
	return JObject<JMITestClassTag>::callStatic<std::string>(__func__, beginIndex, endIndex, s);
}

std::string JMITestUncached::sub(jint beginIndex, jint endIndex) const
{
	return obj.call<std::string>(__func__, beginIndex, endIndex);
}

std::string JMITestUncached::getStr() const
{
	return obj.call<std::string>("getStr");
}

std::vector<std::string> JMITestUncached::getStrArrayS()
{
	return JObject<JMITestClassTag>::callStatic<std::vector<std::string>>(__func__);
}

std::vector<std::string> JMITestUncached::getStrArray() const
{
	return obj.call<std::vector<std::string>>(__func__);
}

std::vector<jint> JMITestUncached::getIntArray() const
{
	return obj.call<std::vector<jint>>(__func__);
}

void JMITestUncached::getIntArrayAsParam(jint v[2]) const
{
	// now v is jint*
	jint out[2];
	obj.call(__func__, std::ref(out));
	v[0] = out[0];
	v[1] = out[1];
}

void JMITestUncached::getIntArrayAsParam(std::array<jint, 2>& v) const
{
	obj.call(__func__, std::ref(v));
}

void test()
{
    cout << "JMI Test on thread: " << this_thread::get_id() << endl;
    auto env = getEnv();
    TEST(env);
    jstring raw_str = env->NewStringUTF("jmi");
    TEST(raw_str);
    auto jv_str = jmi::detail::to_jvalue(raw_str, env);
    TEST(jv_str.l == raw_str);
    TEST(jmi::to_string(raw_str, env) == "jmi");
    env->DeleteLocalRef(raw_str);
    TEST(jmi::to_string(LocalRef{jmi::from_string("owned", env), env}, env) == "owned");
    jintArray raw_arr = env->NewIntArray(2);
    TEST(raw_arr);
    auto jv_arr = jmi::detail::to_jvalue(raw_arr, env);
    TEST(jv_arr.l == raw_arr);
    env->DeleteLocalRef(raw_arr);
    LocalRef raw_obj = {env->FindClass("java/lang/Object"), env};
    TEST(raw_obj);
    auto jv_obj = jmi::detail::to_jvalue((jobject)raw_obj, env);
    TEST(jv_obj.l == (jobject)raw_obj);
	const jbyte cs[] = {'1', '2', '3'};
    std::array<jbyte, 3> cxxa{'a', 'b', 'c'};
	//static_assert(ct_string("1") + "2" + "3" == ct_string("123"));
	//static_assert(jmi::signature_of<decltype(cxxa)>() == JMISTR("[B"));
	struct JString : jmi::ClassTag {
		static constexpr auto name() { return jmi::signature<std::string>::value;};//jmi::signature_of<std::string>();}
	};
	jmi::JObject<JString> jstr0;
	TEST(jstr0.create(cxxa));
	auto jstr = std::move(jstr0);
	auto js2 = jstr;
	TEST(jstr.call<jint>("length") == 3);
	TEST(jstr.error().empty());
	cout << jstr.signature().size() << jstr.signature().data() << endl << flush;
	TEST(jstr.signature() == "Ljava/lang/String;");
	jstr.reset();
	TEST(jstr.create("abcd"));
	TEST(jstr.call<jint>("length") == 4);
	jchar ccc = jstr.call<jchar>("charAt", (jint)2);
	TEST(ccc == 'c');
	TEST(ccc == 'c');
	TEST(jstr.error().empty());
	//jmethodID mid= env->GetMethodID(js.get_class(),"charAt", "(I)C");
	//std::cout << "[2]:" <<(char)env->CallCharMethod(js.instance(), mid, 2) << endl;
	string sss = jmi::JObject<JString>::callStatic<std::string>("valueOf", (jint)123);
	TEST(sss == "123");
	int ic = jstr.call<jint>("indexOf", std::string("c"), (jint)1);
	TEST(ic == 2);
	struct IndexOf : jmi::MethodTag { static const char* name() {return "indexOf";} };
	ic = jstr.call<jint,IndexOf>(std::string("c"), (jint)1);
	TEST(ic == 2);
	TEST(jstr.error().empty());
	ic = jstr.call<jint,IndexOf>(std::string("c"), (jint)1);
	TEST(ic == 2);
	TEST(jstr.error().empty());
#if (JMI_CXX20 + 0)
	cout << ">>>>>>>>>>>>testing call<T, ct_string> / callStatic<T, ct_string>..." << endl;
	TEST((jstr.call<jint, "length">() == 4));
	TEST((jstr.call<jchar, "charAt">((jint)2) == 'c'));
	ic = jstr.call<jint, "indexOf">(std::string("c"), (jint)1);
	TEST(ic == 2);
	ic = jstr.call<jint, "indexOf">(std::string("c"), (jint)1); // cached mid
	TEST(ic == 2);
	TEST(jstr.error().empty());
	sss = jmi::JObject<JString>::callStatic<std::string, "valueOf">((jint)456);
	TEST(sss == "456");
	TEST(jstr.toString() == "abcd"); // uses call<string, "toString">
	TEST(jstr.hashCode() != 0);
#endif
    //jbyte ca[] = {'a', 'b', 'c', 'd'}; // why crash? why const crash?
	jbyte *ca = (jbyte*)"abcd";
    jstr.reset();
	TEST(!jstr.create(ca));

	JMITestUncached::resetStatic();
	JMITestCached::resetStatic();
	struct JMITest : public jmi::ClassTag { static constexpr auto name() {return JMISTR("JMITest");} };
	jmi::JObject<JMITest> test;
	struct Y : public jmi::FieldTag { static const char* name() { return "y";}};
	auto y = test.getStatic<Y, jfloat>();
	TEST(y == 168);
	TEST(jmi::JObject<JMITest>::setStatic<Y>((jfloat)1258));
	auto yyy = test.getStatic<Y, jfloat>();
	TEST(yyy == 1258);

	struct SStr : public jmi::FieldTag { static const char* name() { return "sstr";}};
	auto sstr = jmi::JObject<JMITest>::getStatic<SStr, std::string>();
	TEST(sstr == "static text");
	TEST(jmi::JObject<JMITest>::setStatic<SStr>(std::string(":D setting static string...")));
	sss = jmi::JObject<JMITest>::getStatic<SStr,std::string>();
	TEST(sss == ":D setting static string...");

	cout << ">>>>>>>>>>>>testing Cacheable StaticField APIs..." << endl;
	auto& fsstr = jmi::JObject<JMITest>::staticField<SStr, std::string>();
	TEST(fsstr.get() == ":D setting static string...");
	(void)jmi::JObject<JMITest>::staticField<SStr, std::string>();
	fsstr = jmi::JObject<JMITest>::staticField<SStr, std::string>();
	fsstr.set("Cacheable StaticField sstr set");
	TEST(fsstr.get() == "Cacheable StaticField sstr set");
	fsstr = "Cacheable StaticField sstr =()";
	TEST(fsstr.get() == "Cacheable StaticField sstr =()");

	cout << ">>>>>>>>>>>>testing Uncacheable StaticField APIs..." << endl;
	auto ufsstr = jmi::JObject<JMITest>::staticField<std::string>("sstr");
	TEST(ufsstr.get() == fsstr.get());
	ufsstr = jmi::JObject<JMITest>::staticField<std::string>("sstr");
	ufsstr.set("Uncacheable StaticField sstr set");
	TEST(ufsstr.get() == "Uncacheable StaticField sstr set");
	//cout << "field JMITest.sstr from Uncacheable StaticField object after set(): " << ufsstr.get() << endl;
	ufsstr.set("Uncacheable StaticField sstr =()");
	TEST(ufsstr.get() == string("Uncacheable StaticField sstr =()"));
	//cout << "field JMITest.sstr from Uncacheable StaticField object after =(): " << ufsstr.get() << endl;

	cout << ">>>>>>>>>>>>testing Cacheable field APIs..." << endl;
	TEST(test.create());
#if (JMI_CXX20 + 0)
	test.call<"setX">((jint)42);
	TEST((test.call<jint, "getX">() == 42));
	jmi::JObject<JMITest>::callStatic<"setY">((jfloat)604);
	TEST((jmi::JObject<JMITest>::callStatic<jfloat, "getY">() == 604));
	jmi::JObject<JMITest>::callStatic<"resetStatic">();
	TEST((jmi::JObject<JMITest>::callStatic<jfloat, "getY">() == 168));
	test.call<"setX">((jint)0); // restore for field tests below
#endif
	struct X : public jmi::FieldTag { static const char* name() { return "x";}};
	int x = test.get<X, jint>();
	TEST(x == 0);
	TEST(test.set<X>((jint)3141));

	cout << ">>>>>>>>>>>>testing Unacheable field APIs..." << endl;
	auto str = test.get<std::string>("str");
	TEST(str == "text");
	TEST(test.set("str", std::string(":D setting string...")));
	TEST(test.get<std::string>("str") == ":D setting string...");

	cout << ">>>>>>>>>>>>testing Cacheable Field APIs..." << endl;
	struct Str : public jmi::FieldTag { static const char* name() { return "str";}};
	auto fstr = test.field<Str, std::string>();
	TEST((string)fstr == string(":D setting string..."));
	fstr = test.field<Str, std::string>();
	(void)test.field<Str, std::string>();
	fstr.set("Cacheable Field str set");
	std::string v_fstr = fstr;
	jfieldID id_fstr = fstr;
	TEST(fstr.get() == "Cacheable Field str set");
	fstr = "Cacheable Field str =()";
	TEST(fstr.get() == "Cacheable Field str =()");

	cout << ">>>>>>>>>>>>testing Uncacheable Field APIs..." << endl;
	auto ufstr = test.field<std::string>("str");
	TEST(ufstr.get() == fstr.get());
	ufstr = test.field<std::string>("str");
	TEST(ufstr.get() == fstr.get());
	ufstr.set("Uncacheable Field str =()");
	TEST(ufstr.get() == "Uncacheable Field str =()");

	auto ufself = test.field<JObject<JMITest>>("self");
	JObject<JMITest> ufselfv = ufself;
	ufstr = ufselfv.field<std::string>("str");
	TEST(ufstr.get() == fstr.get());

	cout << ">>>>>>>>>>>>testing JMITestCached APIs..." << endl;
	JMITestCached jtc;
	JMITestCached::setY(604);
	TEST(JMITestCached::getY() == 604);
	TEST(jtc.create());
	jtc.setX(2017);
	TEST(jtc.getX() == 2017);
	jtc.setStr("why");
	TEST(jtc.getStr() == "why");
	jint a0[2]{};
	jtc.getIntArrayAsParam(a0);
	TEST(a0[0] == 1);
	TEST(a0[1] == 2017);
	jtc.setX(2021);
	jtc.getIntArrayAsParam(std::ref(a0));
	TEST(a0[1] == 2021);
	jtc.setX(2017);
	std::array<jint, 2> a1;
	jtc.getIntArrayAsParam(a1);
	TEST(a1[0] == 1);
	TEST(a1[1] == 2017);
	std::valarray<jint> av0 = jtc.getIntArray();
	TEST(av0[0] == 1);
	TEST(av0[1] == 2017);
	auto sa = jtc.getStrArray();
	TEST(sa[0] == jtc.getStr());
	TEST(sa[1] == fsstr.get());
	sa = jtc.getStrArrayS();
	TEST(sa[0] == fsstr.get());
	TEST(jtc.sub(0, 2) == "wh");
	std::clog << "JMITestCached::getSub(0, 3): " << JMITestCached::getSub(0, 3, "1234") << endl;
	TEST(JMITestCached::getSub(1, 3, "1234") == "23");

	array<std::string,1> outs;
	JMITestCached::getSStr(outs);
	TEST(outs[0] == " output  String[]");
	JMITestCached jtc_copy = jtc.getSelf();
	TEST(jtc_copy.getX() == 2017);
	jtc.setX(1231);
	TEST(jtc_copy.getX() == 1231);

	array<JMITestCached,2> selfs;
	jtc.getSelfArray(selfs);
	TEST(selfs[0].getX() == 1231);
	TEST(selfs[1].getX() == 0);

	auto ufself2 = test.field<JMITestCached>("self");
	JMITestCached ufselfv2 = ufself2;
	TEST(ufselfv2.getX() == 3141);

	cout << ">>>>>>>>>>>>testing JMITestUncached APIs..." << endl;
	JMITestUncached jtuc;
	JMITestUncached::setY(604);
	TEST(JMITestUncached::getY() == 604);
	TEST(jtuc.create());
	jtuc.setX(2017);
	TEST(jtuc.getX() == 2017);
	jtuc.setStr("why");
	TEST(jtuc.getStr() == "why");
	jtuc.getIntArrayAsParam(a0);
	TEST(a0[0] == 1);
	TEST(a0[1] == 2017);
	jtuc.getIntArrayAsParam(a1);
	TEST(a1[0] == 1);
	TEST(a1[1] == 2017);
	std::vector<jint> av1 = jtuc.getIntArray();
	TEST(av1[0] == 1);
	TEST(av1[1] == 2017);
	sa = jtuc.getStrArray();
	TEST(sa[0] == jtuc.getStr());
	TEST(sa[1] == fsstr.get());
	sa = jtuc.getStrArrayS();
	TEST(sa[0] == fsstr.get());
	TEST(jtuc.sub(0, 2) == "wh");
	TEST(JMITestUncached::getSub(1, 4, "1234") == "234");
}

void run() {
	test_concurrent_method_first_access();
	test_thread_local_error();
	test_error_reporting();
	test_concurrent_static_field_first_access();
	auto fut = async(launch::async, []{
		test();
	});
	fut.wait();
	async(launch::async, []{
		test();
	}).wait();
	test();
}

extern "C" {
jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved)
{
	std::cout << "JNI_OnLoad" << std::endl;
	JNIEnv* env = nullptr;
	if (vm->GetEnv((void**) &env, JNI_VERSION_1_4) != JNI_OK || !env) {
		std::cerr << "GetEnv for JNI_VERSION_1_4 failed" << std::endl;
		return -1;
	}
    jmi::javaVM(vm);
    return JNI_VERSION_1_4;
}

JNIEXPORT void JNICALL Java_JMITest_nativeTest(JNIEnv *env , jobject thiz, jstring text)
{
	TEST(jmi::to_string(text, env) == "JNI argument");
	TEST(env->GetStringLength(text) == 12);
	run();
	exit(0); // why block if run async test and use pthread tls?
}
} // extern "C"
