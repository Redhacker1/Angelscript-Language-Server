shared class OnFirstFrameAnimator : Animator, ISerializable
{

    void animate(ISceneNode@ node, uint timeMS) override
    {
        IAttributes@ attributes = getSceneAttributes();
        bool isReloaded = attributes.getAttributeAsBool("IRR_Reloaded"); // checks IRR_SCENE_MANAGER_IS_RELOADED_INSTANCE
        bool isEditor = attributes.getAttributeAsBool("IRR_Editor"); // checks IRR_SCENE_MANAGER_IS_EDITOR_INSTANCE

        if (isEditor)
            return; // do not run in editor mode

        if (!RunAlready || (AlsoOnReload && isReloaded))
        {
            if (@Action != null)
            {
                RunAlready = true;
                Action.execute(node);
            }
        }
    }

    // Serialization
    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteBool(AlsoOnReload);
        serializer.WriteS32(0); // reserved

        if (@Action != null)
        {
            serializer.WriteS32(1);
            Action.serialize(serializer);
        }
        else
        {
            serializer.WriteS32(0);
        }
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        AlsoOnReload = deserializer.ReadBool();
        deserializer.ReadS32(); // reserved

        if (deserializer.ReadS32() != 0)
        {
            ICCActionHandler@ h = ICCActionHandler();
            h.deserialize(deserializer);
            @Action = h; // handle assignment
        }
    }

    bool RunAlready;
    bool AlsoOnReload;
    ICCActionHandler@ Action;
}