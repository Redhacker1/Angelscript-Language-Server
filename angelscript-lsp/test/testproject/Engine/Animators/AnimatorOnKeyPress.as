shared class AnimatorOnKeyPress : Animator, ISerializable
{
    AnimatorOnKeyPress()
    {
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        if (node is null)
            return;

        const KeyCode key = KeyCode(KeyCode_);
        const bool downNow = InputHandler::KeyboardKeyDown(key);
        bool eventMatched = false;

        if (KeyPressType == 0)
            eventMatched = InputHandler::KeyboardJustKeyPressed(key);
        else if (KeyPressType == 1)
            eventMatched = WasKeyDown && !downNow;

        WasKeyDown = downNow;
        if (!eventMatched)
            return;

        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null || proxy.isInEditor() || !node.isTrulyVisible())
            return;

        if (IfCameraOnlyDoIfActive && node.getType() == NodeType::FlaceCamera)
        {
            Camera@ activeCamera = getActiveCamera();
            if (activeCamera is null || activeCamera.getAssociatedSceneNode() !is node)
                return;
        }

        proxy.executeAction(ActionHandler, node);
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(KeyPressType);
        serializer.WriteS32(KeyCode_);
        serializer.WriteBool(IfCameraOnlyDoIfActive);
        serializer.WriteS32(0);
        serializer.WriteS32(ActionHandler is null ? 0 : 1);
        if (ActionHandler !is null)
            ActionHandler.serialize(serializer);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        KeyPressType = deserializer.ReadS32();
        KeyCode_ = deserializer.ReadS32();
        IfCameraOnlyDoIfActive = deserializer.ReadBool();
        deserializer.ReadS32();
        @ActionHandler = null;
        if (deserializer.ReadS32() != 0)
        {
            ICCActionHandler@ handler = ICCActionHandler();
            handler.deserialize(deserializer);
            @ActionHandler = handler;
        }
        WasKeyDown = false;
    }

    int KeyPressType = 0;
    int KeyCode_ = int(KeyCode::KeyA);
    bool IfCameraOnlyDoIfActive = true;
    bool WasKeyDown = false;
    ICCActionHandler@ ActionHandler;
}
