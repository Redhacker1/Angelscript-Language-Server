shared class AnimatorTimer : Animator, ISerializable
{
    AnimatorTimer()
    {
        TimeLastTimed = IrrAPI::Time::getRealTimeMS();
    }

    void animate(ISceneNode@ node, uint timeMS)
    {
        if (node is null || IntervalMS <= 0)
            return;

        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null || proxy.isInEditor())
            return;

        const uint64 now = IrrAPI::Time::getRealTimeMS();
        if (now - TimeLastTimed > uint64(IntervalMS))
        {
            proxy.executeAction(ActionHandler, node);
            TimeLastTimed = now;
        }
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(IntervalMS);
        serializer.WriteS32(0);
        serializer.WriteS32(ActionHandler is null ? 0 : 1);
        if (ActionHandler !is null)
            ActionHandler.serialize(serializer);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        IntervalMS = deserializer.ReadS32();
        deserializer.ReadS32();
        @ActionHandler = null;
        if (deserializer.ReadS32() != 0)
        {
            ICCActionHandler@ handler = ICCActionHandler();
            handler.deserialize(deserializer);
            @ActionHandler = handler;
        }
        TimeLastTimed = IrrAPI::Time::getRealTimeMS();

        //x = int;
    }

    int IntervalMS = 5000;
    uint64 TimeLastTimed;
    ICCActionHandler@ ActionHandler;
}
