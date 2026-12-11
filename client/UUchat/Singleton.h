#ifndef SINGLETON_H
#define SINGLETON_H

template <typename T>
class Singleton{
public:
    static T& GetInstance(){
        static T _instance;
        return _instance;
    }
    Singleton(const Singleton&) = delete;
    Singleton(Singleton&&) = delete;
    Singleton& operator=(const Singleton&) = delete;
    Singleton& operator=(Singleton&&) = delete;
protected:
    Singleton() = default;
    ~Singleton() = default;
};

#endif // SINGLETON_H
