#pragma once

#include <memory>
#include <type_traits>
#include <utility>

// 对一个可调用对象的引用，只在它活着时能用。用在“当场调用、不保存”的参数上，
// 比 std::function 或模板参数省很多代码。
template <class>
class FunctionRef;

template <class Result, class... Args>
class FunctionRef<Result(Args...)> {
public:
    FunctionRef() = default;
    template <class Callable>
        requires(!std::is_same_v<std::remove_cvref_t<Callable>, FunctionRef>)
    FunctionRef(Callable&& callable)
        : object_(const_cast<void*>(static_cast<const void*>(std::addressof(callable)))),
          call_([](void* object, Args... args) -> Result {
              return (*static_cast<std::remove_reference_t<Callable>*>(object))(std::forward<Args>(args)...);
          }) {}

    Result operator()(Args... args) const { return call_(object_, std::forward<Args>(args)...); }

private:
    void* object_ = nullptr;
    Result (*call_)(void*, Args...) = nullptr;
};
