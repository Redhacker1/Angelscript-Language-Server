// FPS camera control. Camera and mouse-restraint operations are provided by the host.
shared class AnimatorCameraFPS : Animator, ISerializable, IScriptCloneable, IScriptAttributeSerializable
{
    void animate(ISceneNode@ node, uint timeMs)
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy is null)
            return;

        ISceneNode@ previous = proxy.getAnimatedNode();
        if (!proxy.isSameAnimatedNode(node))
        {
            stopPhysicsMovement(previous);
            resetRuntime();
        }
        if (node is null || node.getType() != NodeType::FlaceCamera)
            return;

        if (proxy.isInEditor())
            return;

        if (Paused || !IsAnimatorCameraActive(node))
        {
            stopPhysicsMovement(node);
            resetRuntime();
            return;
        }

        const bool restrained = IsAnimatorMouseRestrained();
        const bool captured = InputHandler::GetMouseCaptureState();
        const bool mouseDown = InputHandler::KeyboardKeyDown(KeyCode::LeftButton);
        vector2df cursorPosition = GetAnimatorCursorPosition();
        bool skipMouse = false;
        if (FirstUpdate)
        {
            node.updateAbsolutePosition();
            vector3df forward = GetAnimatorCameraForward(node);
            if (forward.getLengthSQ() > 0.000001f)
            {
                forward.normalize();
                CameraYaw = atan2(-forward.X, -forward.Z) * 57.29577951308232f;
                CameraPitch = -asin(clamp(forward.Y, -1.0f, 1.0f)) * 57.29577951308232f;
            }
            LastAnimationTime = timeMs;
            MouseWasRestrained = restrained;
            MouseWasCaptured = captured;
            MouseWasClickToLook = MovementOnlyWhenMouseDown;
            MouseWasDown = mouseDown;
            MouseDownPosition = cursorPosition;
            if (restrained && !captured && !MovementOnlyWhenMouseDown)
            {
                CenterAnimatorCursor();
                cursorPosition = CenterCursor = GetAnimatorCursorPosition();
            }
            FirstUpdate = false;
            skipMouse = true;
        }

        float timeDiff = float(timeMs - LastAnimationTime);
        LastAnimationTime = timeMs;

        // Ignore the transition frame so stale motion is not applied on capture or click.
        bool looking = MovementOnlyWhenMouseDown ? mouseDown : restrained;
        if ((!MovementOnlyWhenMouseDown && restrained && !MouseWasRestrained) ||
            (MovementOnlyWhenMouseDown && mouseDown && !MouseWasDown) ||
            captured != MouseWasCaptured || MovementOnlyWhenMouseDown != MouseWasClickToLook)
        {
            skipMouse = true;
            MouseDownPosition = cursorPosition;
            if (restrained && !captured && !MovementOnlyWhenMouseDown)
            {
                CenterAnimatorCursor();
                CenterCursor = GetAnimatorCursorPosition();
            }
        }
        if (looking && !skipMouse)
        {
            vector2df delta;
            if (captured)
            {
                vector2di size = GetAnimatorCursorSize();
                vector2di motion = InputHandler::MouseDelta();
                if (size.X > 0 && size.Y > 0)
                    delta = vector2df(float(motion.X) / float(size.X), float(motion.Y) / float(size.Y));
            }
            else
                delta = MovementOnlyWhenMouseDown ? cursorPosition - MouseDownPosition : cursorPosition - CenterCursor;
            CameraYaw += delta.X * RotateSpeed;
            CameraPitch += delta.Y * RotateSpeed * (MouseYInverted ? -1.0f : 1.0f);
            CameraPitch = clamp(CameraPitch, -MaxVerticalAngle, MaxVerticalAngle);
            if (!captured && MovementOnlyWhenMouseDown)
                MouseDownPosition = cursorPosition;
            else if (!captured && (delta.X != 0.0f || delta.Y != 0.0f))
            {
                CenterAnimatorCursor();
                CenterCursor = GetAnimatorCursorPosition();
            }
        }
        MouseWasRestrained = restrained;
        MouseWasCaptured = captured;
        MouseWasClickToLook = MovementOnlyWhenMouseDown;
        MouseWasDown = mouseDown;

        const float yaw = -CameraYaw * 0.017453292519943295f;
        const float pitch = -CameraPitch * 0.017453292519943295f;
        vector3df targetDir(cos(pitch) * sin(yaw), sin(pitch), -cos(pitch) * cos(yaw));
        targetDir.normalize();

        AnimatorCollisionResponse@ collision = node.findAnimatorOf<AnimatorCollisionResponse>();
        bool physicsMovement = collision !is null;
        vector3df moveDir = targetDir;
        if (NoVerticalMovement || physicsMovement)
        {
            moveDir.Y = 0.0f;
            moveDir.normalize();
        }
        // The camera up vector is not exposed by the camera bridge.
        vector3df strafe = targetDir.crossProduct(vector3df(0, 1, 0));
        if (NoVerticalMovement || physicsMovement)
            strafe.Y = 0.0f;
        strafe.normalize();

        vector3df direction;
        if (InputHandler::KeyboardKeyDown(KeyCode::Up) || InputHandler::KeyboardKeyDown(KeyCode::KeyW))
            direction += moveDir;
        if (InputHandler::KeyboardKeyDown(KeyCode::Down) || InputHandler::KeyboardKeyDown(KeyCode::KeyS))
            direction -= moveDir;
        if (InputHandler::KeyboardKeyDown(KeyCode::Left) || InputHandler::KeyboardKeyDown(KeyCode::KeyA))
            direction += strafe;
        if (InputHandler::KeyboardKeyDown(KeyCode::Right) || InputHandler::KeyboardKeyDown(KeyCode::KeyD))
            direction -= strafe;

        {
            vector3df position = node.getPosition();
            vector3df movement;
            float movementTime = physicsMovement ? max(timeDiff, 1.0f) : timeDiff;
            if (direction.getLengthSQ() > 0.0000000001f)
            {
                direction.normalize();
                movement = direction * (movementTime * MoveSpeed);
                position += movement;
            }
            if (MoveSmoothing > 0)
            {
                if (movement.getLengthSQ() > 0.0000000001f && timeDiff > 0.0f)
                {
                    LastMoveVector = movement * (1.0f / movementTime);
                    LastMoveTime = timeMs;
                }
                else if (LastMoveVector.getLengthSQ() > 0.0000000001f && timeMs >= LastMoveTime)
                {
                    uint smoothTime = timeMs - LastMoveTime;
                    if (smoothTime > 0 && smoothTime < uint(MoveSmoothing))
                        position += LastMoveVector * (0.5f * (1.0f - float(smoothTime) / float(MoveSmoothing)) * timeDiff);
                    else
                    {
                        LastMoveVector = vector3df(0, 0, 0);
                        LastMoveTime = 0;
                    }
                }
            }
            if (physicsMovement)
                collision.moveTo(node, position, movementTime);
            else
                node.setPosition(position);
        }

        if (InputHandler::KeyboardKeyDown(KeyCode::Space))
        {
            if (LastTimeJumpKeyWasUp && collision !is null && !collision.isFalling())
            {
                LastTimeJumpKeyWasUp = false;
                collision.jump(JumpSpeed);
            }
        }
        else
            LastTimeJumpKeyWasUp = true;

        SetAnimatorCameraForward(node, targetDir);
    }

    void stopPhysicsMovement(ISceneNode@ node)
    {
        if (node is null)
            return;
        AnimatorCollisionResponse@ collision = node.findAnimatorOf<AnimatorCollisionResponse>();
        if (collision !is null)
            collision.clearPhysicsLinearVelocity();
    }

    void resetRuntime()
    {
        FirstUpdate = true;
        LastAnimationTime = 0;
        LastMoveTime = 0;
        LastMoveVector = vector3df(0, 0, 0);
        LastTimeJumpKeyWasUp = false;
        MouseWasDown = false;
        MouseWasRestrained = false;
        MouseWasCaptured = false;
        MouseWasClickToLook = false;
    }

    void reset()
    {
        IAnimator@ proxy = internal_GetAnimProxy(this);
        if (proxy !is null)
            stopPhysicsMovement(proxy.getAnimatedNode());
        resetRuntime();
    }

    void OnBeforeDeletingFromScene()
    {
        reset();
    }

    void setIsPaused(bool paused)
    {
        Paused = paused;
        if (paused)
            reset();
    }

    bool isPaused() const { return Paused; }
    bool isMovementOnlyWhenMouseDown() const { return MovementOnlyWhenMouseDown; }
    void setMovementOnlyWhenMouseDown(bool value) { MovementOnlyWhenMouseDown = value; }
    float getMoveSpeed() const { return MoveSpeed; }
    void setMoveSpeed(float value) { MoveSpeed = value; }
    float getRotateSpeed() const { return RotateSpeed; }
    void setRotateSpeed(float value) { RotateSpeed = value; }
    void setJumpSpeed(float value) { JumpSpeed = value; }
    void setMoveSmoothing(int value) { MoveSmoothing = value; }
    void setVerticalMovement(bool allow) { NoVerticalMovement = !allow; }
    void setNoVerticalMovement(bool value) { NoVerticalMovement = value; }
    void setYInverted(bool value) { MouseYInverted = value; }
    bool getChildrenDontUseZBuffer() const { return ChildrenDontUseZBuffer; }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteF32(MaxVerticalAngle);
        serializer.WriteF32(MoveSpeed);
        serializer.WriteF32(RotateSpeed);
        serializer.WriteF32(JumpSpeed);
        serializer.WriteBool(NoVerticalMovement);
        int flags = (MovementOnlyWhenMouseDown ? 1 : 0) | (MoveSmoothing != 0 ? 2 : 0) | (ChildrenDontUseZBuffer ? 4 : 0);
        serializer.WriteS32(flags);
        if (MoveSmoothing != 0)
            serializer.WriteS32(MoveSmoothing);
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        MaxVerticalAngle = deserializer.ReadF32();
        MoveSpeed = deserializer.ReadF32();
        RotateSpeed = deserializer.ReadF32();
        JumpSpeed = deserializer.ReadF32();
        NoVerticalMovement = deserializer.ReadBool();
        int flags = deserializer.ReadS32();
        MovementOnlyWhenMouseDown = (flags & 1) != 0;
        MoveSmoothing = (flags & 2) != 0 ? deserializer.ReadS32() : 0;
        ChildrenDontUseZBuffer = (flags & 4) != 0;
        reset();
    }

    void serializeAttributes(IAttributes@ attributes)
    {
        attributes.addFloat("MoveSpeed", MoveSpeed);
        attributes.addFloat("RotateSpeed", RotateSpeed);
        attributes.addFloat("JumpSpeed", JumpSpeed);
        attributes.addFloat("MaxVerticalAngle", MaxVerticalAngle);
        attributes.addBool("CanFly", !NoVerticalMovement);
        attributes.addBool("LookOnlyWhenMouseDown", MovementOnlyWhenMouseDown);
        attributes.addBool("SmoothMoving", MoveSmoothing != 0);
        if (MoveSmoothing != 0)
            attributes.addInt("MsToSlowDown", MoveSmoothing);
        IAnimator@ proxy = internal_GetAnimProxy(this);
        ISceneNode@ node = proxy is null ? null : proxy.getAnimatedNode();
        if (proxy !is null && proxy.isInEditor() && node !is null && internal_GameAIChildCount(node) != 0)
            attributes.addBool("DisableClippingForChildNodes", ChildrenDontUseZBuffer);
    }

    void deserializeAttributes(IAttributes@ attributes)
    {
        attributes.getAttributeAsFloat("MoveSpeed", MoveSpeed);
        attributes.getAttributeAsFloat("RotateSpeed", RotateSpeed);
        attributes.getAttributeAsFloat("JumpSpeed", JumpSpeed);
        attributes.getAttributeAsFloat("MaxVerticalAngle", MaxVerticalAngle);
        NoVerticalMovement = !attributes.getAttributeAsBool("CanFly");
        MovementOnlyWhenMouseDown = attributes.getAttributeAsBool("LookOnlyWhenMouseDown");
        MoveSmoothing = 0;
        if (attributes.getAttributeAsBool("SmoothMoving"))
        {
            MoveSmoothing = 250;
            if (attributes.attributeExists("MsToSlowDown"))
                attributes.getAttributeAsInt("MsToSlowDown", MoveSmoothing);
            if (MoveSmoothing < 0)
                MoveSmoothing = 0;
        }
        if (attributes.attributeExists("DisableClippingForChildNodes"))
            ChildrenDontUseZBuffer = attributes.getAttributeAsBool("DisableClippingForChildNodes");
    }

    INativeBridge@ createClone()
    {
        AnimatorCameraFPS@ clone = AnimatorCameraFPS();
        clone.MaxVerticalAngle = MaxVerticalAngle;
        clone.MoveSpeed = MoveSpeed;
        clone.RotateSpeed = RotateSpeed;
        clone.JumpSpeed = JumpSpeed;
        clone.NoVerticalMovement = NoVerticalMovement;
        clone.MovementOnlyWhenMouseDown = MovementOnlyWhenMouseDown;
        clone.MoveSmoothing = MoveSmoothing;
        clone.MouseYInverted = MouseYInverted;
        return clone;
    }

    float MaxVerticalAngle = 88.0f;
    float MoveSpeed = 0.1f;
    float RotateSpeed = 300.0f;
    float JumpSpeed = 4.0f;
    bool NoVerticalMovement = false;
    bool MovementOnlyWhenMouseDown = false;
    bool ChildrenDontUseZBuffer = true;
    int MoveSmoothing = 0;
    bool MouseYInverted = false;
    bool Paused = false;

    bool FirstUpdate = true;
    bool MouseWasDown = false;
    bool MouseWasRestrained = false;
    bool MouseWasCaptured = false;
    bool MouseWasClickToLook = false;
    vector2df MouseDownPosition;
    vector2df CenterCursor;
    bool LastTimeJumpKeyWasUp = false;
    uint LastAnimationTime = 0;
    uint LastMoveTime = 0;
    vector3df LastMoveVector;
    float CameraYaw = 0.0f;
    float CameraPitch = 0.0f;
}