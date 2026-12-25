int runNativeApi(Native::Counter@ counter, Native::Callback@ callback) {
    callback(counter.getValue());
    return Native::getAmount(0);
}
