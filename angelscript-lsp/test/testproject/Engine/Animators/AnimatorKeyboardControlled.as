shared class AnimatorKeyboardControlled : Animator, ISerializable, IScriptCloneable, IScriptAttributeSerializable
{
    AnimatorKeyboardControlled()
    {
        PrimaryKeys = {int(KeyCode::Up), int(KeyCode::Down), int(KeyCode::Left), int(KeyCode::Right), int(KeyCode::Space)};
        AlternateKeys = {int(KeyCode::KeyW), int(KeyCode::KeyS), int(KeyCode::KeyA), int(KeyCode::KeyD), 0};
    }

    float getMoveSpeed() const { return MoveSpeed; }
    void setMoveSpeed(float speed) { MoveSpeed = speed; }
    float getRotateSpeed() const { return RotateSpeed; }
    void setRotateSpeed(float speed) { RotateSpeed = speed; }
    void setJumpSpeed(float speed) { JumpSpeed = speed; }

    // Actions: forward, backward, turn left, turn right, jump.
    void setKeyMapping(uint action, KeyCode primary, KeyCode alternate = KeyCode::Zero)
    {
        if (action >= 5) return;
        PrimaryKeys[action] = int(primary);
        AlternateKeys[action] = int(alternate);
    }

    bool keyDown(int key) const
    {
        return key > 0 && key < 255 && InputHandler::KeyboardKeyDown(KeyCode(key));
    }

    bool actionDown(uint action) const
    {
        return keyDown(PrimaryKeys[action]) || keyDown(AlternateKeys[action]);
    }

    void stopNode(ISceneNode@ node)
    {
        if (node is null) return;
        AnimatorCollisionResponse@ collision = node.findAnimatorOf<AnimatorCollisionResponse>();
        if (collision !is null)
            collision.clearPhysicsLinearVelocity();
    }

    void reset()
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy !is null) stopNode(proxy.getAnimatedNode());
        AcceleratedSpeed = 0.0f;
        AccelerationIsForward = false;
        JumpKeyWasDown = false;
        FirstUpdate = true;
        CurrentAnimation = -1;
        CurrentAnimationName = "";
    }

    void OnBeforeDeletingFromScene() { reset(); }

    void fillAnimationNames(IAnimator@ proxy, ISceneNode@ node)
    {
        const bool fillStand = StandAnimation.isEmpty();
        const bool fillWalk = WalkAnimation.isEmpty();
        const bool fillRun = RunAnimation.isEmpty();
        const bool fillJump = JumpAnimation.isEmpty();
        int standScore = 0, walkScore = 0, runScore = 0;
        int count = internal_GameAIEditorAnimationCount(proxy, node);
        for (int i = 0; i < count; ++i)
        {
            string name = internal_GameAIEditorAnimationName(proxy, node, i);
            string lower = name.toLower();
            if (fillStand)
            {
                if (lower == "stand" && standScore < 100) { standScore = 100; StandAnimation = name; }
                if (lower.findFirst("stand") != -1 && standScore < 10) { standScore = 10; StandAnimation = name; }
            }
            if (fillWalk)
            {
                if (lower == "walk" && walkScore < 100) { walkScore = 100; WalkAnimation = name; }
                if (lower.findFirst("walk") != -1 && walkScore < 10) { walkScore = 10; WalkAnimation = name; }
                if (lower.findFirst("run") != -1 && walkScore < 5) { walkScore = 5; WalkAnimation = name; }
            }
            if (fillRun)
            {
                if (lower == "run" && runScore < 100) { runScore = 100; RunAnimation = name; }
                if (lower.findFirst("run") != -1 && runScore < 10) { runScore = 10; RunAnimation = name; }
                if (lower.findFirst("walk") != -1 && runScore < 5) { runScore = 5; RunAnimation = name; }
            }
            if (fillJump && lower == "attack_walk") JumpAnimation = name;
        }
    }

    void setAnimation(ISceneNode@ node, int animation, const string &in name)
    {
        if (CurrentAnimation == animation && CurrentAnimationName == name) return;
        internal_GameAISetAnimation(node, animation == 2 ? 2 : 0, name);
        CurrentAnimation = animation;
        CurrentAnimationName = name;
    }

    bool isGrounded(AnimatorCollisionResponse@ collision) const
    {
        return collision !is null && collision.isUsingPhysics() && !collision.isFalling();
    }

    void animate(ISceneNode@ node, uint timeMs) override
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null) return;
        ISceneNode@ previous = proxy.getAnimatedNode();
        if (!proxy.isSameAnimatedNode(node))
        {
            stopNode(previous);
            AcceleratedSpeed = 0.0f;
            AccelerationIsForward = false;
            JumpKeyWasDown = false;
            FirstUpdate = true;
            CurrentAnimation = -1;
            LastJumpTime = timeMs;
            if (node !is null && proxy.isInEditor()) fillAnimationNames(proxy, node);
        }
        if (node is null) return;
        if (FirstUpdate)
        {
            LastAnimationTime = timeMs;
            FirstUpdate = false;
        }
        if (proxy.isInEditor()) return;

        const bool jumpDown = actionDown(4);
        if (DisableWithoutActiveCamera)
        {
            Camera@ camera = getActiveCamera();
            ISceneNode@ cameraNode = camera is null ? null : camera.getAssociatedSceneNode();
            AnimatorThirdPersonCamera@ followCamera = cameraNode is null ? null : cameraNode.findAnimatorOf<AnimatorThirdPersonCamera>();
            if (followCamera !is null && followCamera.getNodeToFollow(cameraNode) !is node)
            {
                stopNode(node);
                AcceleratedSpeed = 0.0f;
                LastAnimationTime = timeMs;
                JumpKeyWasDown = jumpDown;
                return;
            }
        }

        uint elapsed = timeMs - LastAnimationTime;
        LastAnimationTime = timeMs;
        const float delta = float(elapsed);
        vector3df rotation = node.getRotation();
        if (actionDown(2)) rotation.Y -= delta * RotateSpeed * 0.001f;
        if (actionDown(3)) rotation.Y += delta * RotateSpeed * 0.001f;
        node.setRotation(rotation);

        AnimatorCollisionResponse@ collision = node.findAnimatorOf<AnimatorCollisionResponse>();
        const bool physics = collision !is null;
        const bool grounded = isGrounded(collision);
        const bool backward = actionDown(1);
        const bool forward = actionDown(0);
        const bool running = keyDown(int(KeyCode::Shift)) || keyDown(int(KeyCode::LeftShift)) || keyDown(int(KeyCode::RightShift));
        const float targetSpeed = running ? RunSpeed : MoveSpeed;
        const float movementTime = physics ? max(delta, 1.0f) : delta;
        float speed = targetSpeed * movementTime;
        if (UseAcceleration && elapsed != 0)
        {
            if (forward || backward)
            {
                if (AccelerationIsForward != forward)
                {
                    if (DecelerationSpeed == 0.0f) AcceleratedSpeed *= -1.0f;
                    else AcceleratedSpeed = 0.0f;
                }
                AccelerationIsForward = !backward;
                AcceleratedSpeed += AccelerationSpeed * targetSpeed * (delta / 1000.0f);
                if (AcceleratedSpeed > targetSpeed) AcceleratedSpeed = targetSpeed;
                speed = AcceleratedSpeed * movementTime;
            }
            else if (DecelerationSpeed == 0.0f)
                AcceleratedSpeed = 0.0f;
            else
            {
                AcceleratedSpeed -= DecelerationSpeed * targetSpeed * (delta / 1000.0f);
                if (AcceleratedSpeed < 0.0f) AcceleratedSpeed = 0.0f;
                speed = AcceleratedSpeed * movementTime;
            }
        }

        matrix4 additional;
        additional.setRotationDegrees(AdditionalRotationForLooking);
        vector3df forwardVector(additional.getElement(2, 0), additional.getElement(2, 1), additional.getElement(2, 2));
        matrix4 facing;
        facing.setRotationDegrees(rotation);
        vector3df direction(
            forwardVector.X * facing.getElement(0, 0) + forwardVector.Y * facing.getElement(1, 0) + forwardVector.Z * facing.getElement(2, 0),
            forwardVector.X * facing.getElement(0, 1) + forwardVector.Y * facing.getElement(1, 1) + forwardVector.Z * facing.getElement(2, 1),
            forwardVector.X * facing.getElement(0, 2) + forwardVector.Y * facing.getElement(1, 2) + forwardVector.Z * facing.getElement(2, 2));
        if (physics) direction.Y = 0.0f;
        direction.normalize();
        const bool hasInput = forward || backward;
        const bool moving = hasInput || (UseAcceleration && AcceleratedSpeed != 0.0f);
        if (backward || (!hasInput && !AccelerationIsForward)) direction *= -1.0f;

        if (physics || (moving && speed != 0.0f))
        {
            vector3df destination = node.getPosition();
            if (moving)
                destination += direction * speed;
            if (physics)
                collision.moveTo(node, destination, movementTime);
            else
                node.setPosition(destination);
        }

        if (moving)
            setAnimation(node, running ? 3 : 1, running ? RunAnimation : WalkAnimation);
        else if ((collision is null || grounded) && CurrentAnimation > 0)
            setAnimation(node, 0, StandAnimation);

        if (jumpDown && (!physics || !JumpKeyWasDown) && grounded)
        {
            uint minJumpTime = 0;
            PhysicsSimulation@ simulation = getCurrentPhysicsSimulation();
            if (simulation !is null)
            {
                float gravity = abs(simulation.getGravity().Y);
                if (gravity > 0.000001f && JumpSpeed > 0.0f)
                    minJumpTime = uint(JumpSpeed / gravity * 2000.0f);
            }
            if (!PauseAfterJump || timeMs - LastJumpTime > minJumpTime)
            {
                collision.jump(JumpSpeed);
                setAnimation(node, 2, JumpAnimation);
                LastJumpTime = timeMs;
            }
        }
        JumpKeyWasDown = jumpDown;
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteS32(0);
        serializer.WriteF32(RunSpeed);
        serializer.WriteF32(MoveSpeed);
        serializer.WriteF32(RotateSpeed);
        serializer.WriteF32(JumpSpeed);
        serializer.Write3DVectF(AdditionalRotationForLooking);
        serializer.WriteString(StandAnimation);
        serializer.WriteString(WalkAnimation);
        serializer.WriteString(JumpAnimation);
        serializer.WriteString(RunAnimation);
        int flags = (DisableWithoutActiveCamera ? 1 : 0) | (UseAcceleration ? 2 : 0) | (PauseAfterJump ? 4 : 0);
        serializer.WriteS32(flags);
        if (UseAcceleration)
        {
            serializer.WriteF32(AccelerationSpeed);
            serializer.WriteF32(DecelerationSpeed);
        }
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        reset();
        deserializer.ReadS32();
        RunSpeed = deserializer.ReadF32();
        MoveSpeed = deserializer.ReadF32();
        RotateSpeed = deserializer.ReadF32();
        JumpSpeed = deserializer.ReadF32();
        AdditionalRotationForLooking = deserializer.Read3DVectF();
        StandAnimation = deserializer.ReadString();
        WalkAnimation = deserializer.ReadString();
        JumpAnimation = deserializer.ReadString();
        RunAnimation = deserializer.ReadString();
        int flags = deserializer.ReadS32();
        DisableWithoutActiveCamera = (flags & 1) != 0;
        UseAcceleration = (flags & 2) != 0;
        PauseAfterJump = (flags & 4) != 0;
        if (UseAcceleration)
        {
            AccelerationSpeed = deserializer.ReadF32();
            DecelerationSpeed = deserializer.ReadF32();
        }
    }

    void addAnimationAttribute(IAttributes@ attributes, IAnimator@ proxy, ISceneNode@ node, const string &in key, const string &in value)
    {
        array<string> names;
        int count = node is null || proxy is null ? 0 : internal_GameAIEditorAnimationCount(proxy, node);
        int selected = -1;
        for (int i = 0; i < count; ++i)
        {
            string name = internal_GameAIEditorAnimationName(proxy, node, i);
            if (name == value) selected = int(names.length());
            names.insertLast(name);
        }
        if (selected < 0)
        {
            selected = int(names.length());
            names.insertLast(value);
        }
        if (!value.isEmpty()) names.insertLast("");
        internal_AddAttributeEnum(attributes, key, selected, names);
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        attributes.addFloat("MoveSpeed", MoveSpeed);
        attributes.addFloat("RotateSpeed", RotateSpeed);
        attributes.addFloat("JumpSpeed", JumpSpeed);
        attributes.addFloat("RunSpeed", RunSpeed);
        IAnimator@ proxy = internal_GetAnimProxy(this);
        ISceneNode@ node = proxy is null ? null : proxy.getAnimatedNode();
        addAnimationAttribute(attributes, proxy, node, "StandAnimation", StandAnimation);
        addAnimationAttribute(attributes, proxy, node, "WalkAnimation", WalkAnimation);
        addAnimationAttribute(attributes, proxy, node, "RunAnimation", RunAnimation);
        addAnimationAttribute(attributes, proxy, node, "JumpAnimation", JumpAnimation);
        attributes.addVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
        attributes.addBool("DisableWithoutActiveCamera", DisableWithoutActiveCamera);
        attributes.addBool("UseAcceleration", UseAcceleration);
        if (UseAcceleration)
        {
            attributes.addFloat("AccelerationSpeed", AccelerationSpeed);
            attributes.addFloat("DecelerationSpeed", DecelerationSpeed);
        }
        attributes.addBool("PauseAfterJump", PauseAfterJump);
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        attributes.getAttributeAsFloat("MoveSpeed", MoveSpeed);
        attributes.getAttributeAsFloat("RotateSpeed", RotateSpeed);
        attributes.getAttributeAsFloat("JumpSpeed", JumpSpeed);
        attributes.getAttributeAsFloat("RunSpeed", RunSpeed);
        StandAnimation = internal_GameAIReadEnum(attributes, "StandAnimation");
        WalkAnimation = internal_GameAIReadEnum(attributes, "WalkAnimation");
        RunAnimation = internal_GameAIReadEnum(attributes, "RunAnimation");
        JumpAnimation = internal_GameAIReadEnum(attributes, "JumpAnimation");
        attributes.getAttributeAsVector3d("AdditionalRotationForLooking", AdditionalRotationForLooking);
        DisableWithoutActiveCamera = attributes.getAttributeAsBool("DisableWithoutActiveCamera");
        UseAcceleration = attributes.getAttributeAsBool("UseAcceleration");
        if (UseAcceleration)
        {
            if (attributes.attributeExists("AccelerationSpeed"))
            {
                attributes.getAttributeAsFloat("AccelerationSpeed", AccelerationSpeed);
                AccelerationSpeed = clamp(AccelerationSpeed, 0.0f, 1.0f);
            }
            if (attributes.attributeExists("DecelerationSpeed"))
            {
                attributes.getAttributeAsFloat("DecelerationSpeed", DecelerationSpeed);
                DecelerationSpeed = clamp(DecelerationSpeed, 0.0f, 1.0f);
            }
        }
        PauseAfterJump = attributes.getAttributeAsBool("PauseAfterJump");
        CurrentAnimation = -1;
    }

    INativeBridge@ createClone()
    {
        AnimatorKeyboardControlled@ clone = AnimatorKeyboardControlled();
        clone.MoveSpeed = MoveSpeed;
        clone.RunSpeed = RunSpeed;
        clone.RotateSpeed = RotateSpeed;
        clone.JumpSpeed = JumpSpeed;
        clone.AdditionalRotationForLooking = AdditionalRotationForLooking;
        clone.StandAnimation = StandAnimation;
        clone.WalkAnimation = WalkAnimation;
        clone.JumpAnimation = JumpAnimation;
        clone.RunAnimation = RunAnimation;
        clone.DisableWithoutActiveCamera = DisableWithoutActiveCamera;
        clone.UseAcceleration = UseAcceleration;
        clone.PauseAfterJump = PauseAfterJump;
        clone.AccelerationSpeed = AccelerationSpeed;
        clone.DecelerationSpeed = DecelerationSpeed;
        clone.PrimaryKeys = PrimaryKeys;
        clone.AlternateKeys = AlternateKeys;
        return clone;
    }

    float MoveSpeed = 0.1f;
    float RunSpeed = 0.2f;
    float RotateSpeed = 300.0f;
    float JumpSpeed = 0.2f;
    float AccelerationSpeed = 0.1f;
    float DecelerationSpeed = 0.1f;
    vector3df AdditionalRotationForLooking;
    string StandAnimation, WalkAnimation, JumpAnimation, RunAnimation;
    bool DisableWithoutActiveCamera = false;
    bool UseAcceleration = false;
    bool PauseAfterJump = false;
    array<int> PrimaryKeys;
    array<int> AlternateKeys;
    uint LastAnimationTime = 0;
    uint LastJumpTime = 0;
    bool FirstUpdate = true;
    bool JumpKeyWasDown = false;
    float AcceleratedSpeed = 0.0f;
    bool AccelerationIsForward = false;
    int CurrentAnimation = -1;
    string CurrentAnimationName;
}