// filepath: scripting/Engine/AnimatorSourceMovement.as
// Lightweight Source-like movement animator for a camera or scene node.
// Features:
//  - Camera-relative WASD movement
//  - Walk / run
//  - Acceleration + friction
//  - Jump + gravity
//  - Simple ground clamp (replace with raycast for real worlds)

shared class AnimatorSourceMovement : Animator, ISerializable
{

    float PI = 3.14159;
    float RADTODEG = 360 / (PI * 2);
    float DEGTORAD = PI / 180.0;



    // movement state (runtime only)
    vector3df velocity;
    bool onGround = false;

    // timing
    uint lastTimeMs = 0;

    // tuning parameters
    float walkSpeed  = 4.5f;   // m/s
    float runSpeed   = 7.0f;   // m/s
    float accel      = 20.0f;  // m/s²
    float friction   = 8.0f;   // ground friction
    float gravity    = -9.81f; // m/s²
    float jumpSpeed  = 10.0f;   // m/s
    float BodyHeight = 20.0f;
    float Width = 6.0f;

    float airAccel     = 6.0f;   // how fast you can influence direction mid-air
    float airMaxSpeed  = 1.5f;   // cap for wish speed contribution in air  
    float airControl   = 0.3f;   // steering strength (Source-style)

    DynamicBody@ body;

    AnimatorSourceMovement(ISceneNode@ node)
    {
        velocity = vector3df(0, 0, 0);

        vector3df nodePos = node.getAbsolutePosition();
        // Offset the body so its bottom is at the floor (centered vertically)
        float bh = BodyHeight;
        float w = Width / 2;
        vector3df pos = nodePos - vector3df(0, bh / 2.0f, 0);
        @body = DynamicBody(ShapeType::Box, pos, vector3df(0), vector3df(w, bh * 2, w), 1.0f, false);
    }

    void animate(ISceneNode@ node, uint timeMs)
    {
        if (node is null || body is null)
            return;

        // Sync visual node
        node.setPosition(body.getPosition() + vector3df(0, BodyHeight / 2.0f, 0));

        //ICameraSceneNode@ cameraNode = cast<ICameraSceneNode@>(node);

        // Delta time
        float dt = 1.0f / 60.0f;
        if (lastTimeMs != 0 && timeMs > lastTimeMs)
            dt = float(timeMs - lastTimeMs) / 1000.0f;
        lastTimeMs = timeMs;

        dt = clamp(dt, 0.001f, 0.05f);

        // Ground check
        vector3df floorPos;
        onGround = CheckIsOnGround(floorPos);

        // Input
        vector3df wishInput(0,0,0);
        if (InputHandler::KeyboardKeyDown(KeyCode::KeyW)) wishInput.Z += 1;
        if (InputHandler::KeyboardKeyDown(KeyCode::KeyS)) wishInput.Z -= 1;
        if (InputHandler::KeyboardKeyDown(KeyCode::KeyA)) wishInput.X += 1;
        if (InputHandler::KeyboardKeyDown(KeyCode::KeyD)) wishInput.X -= 1;

        bool running =
            InputHandler::KeyboardKeyDown(KeyCode::LeftShift) ||
            InputHandler::KeyboardKeyDown(KeyCode::RightShift);

        float maxSpeed = running ? runSpeed : walkSpeed;

        // Horizontal movement
        if (wishInput.getLength() > 0.001f)
        {
            wishInput = wishInput.normalize();

            vector3df forward(0,0,1);
            //if (cameraNode !is null)
            //    forward = cameraNode.getForward();

            vector3df right = forward.crossProduct(vector3df(0,1,0)).normalize();

            vector3df wishDir =
                forward * wishInput.Z +
                right   * wishInput.X;

            wishDir.Y = 0;
            wishDir = wishDir.normalize();

            if (onGround)
            {
                // ---- Ground acceleration ----
                vector3df wishVel = wishDir * maxSpeed;
                vector3df horizVel(velocity.X, 0, velocity.Z);

                vector3df delta = wishVel - horizVel;
                float maxAccel = accel * dt;

                if (delta.getLength() > maxAccel)
                    delta = delta.normalize() * maxAccel;

                velocity.X += delta.X;
                velocity.Z += delta.Z;
            }
            else
            {
                // ---- Air control ----
                float wishSpeed = min(maxSpeed, airMaxSpeed);
                AirAccelerate(wishDir, wishSpeed, airAccel, dt);

                // Optional Source-style steering (feels great)
                if (airControl > 0.0f)
                {
                    vector3df horizVel(velocity.X, 0, velocity.Z);
                    float speed = horizVel.getLength();

                    if (speed > 0.001f)
                    {
                        vector3df velDir = horizVel.normalize();
                        float dot = velDir.dotProduct(wishDir);

                        if (dot > 0.0f)
                        {
                            float control = airControl * dot * dot * dt;
                            velocity.X += wishDir.X * speed * control;
                            velocity.Z += wishDir.Z * speed * control;
                        }
                    }
                }
            }
        }
        else if (onGround)
        {
            // ---- Ground friction ----
            vector3df horizVel(velocity.X, 0, velocity.Z);
            float speed = horizVel.getLength();

            if (speed > 0.001f)
            {
                float drop = speed * friction * dt;
                float newSpeed = max(0.0f, speed - drop);
                horizVel *= newSpeed / speed;

                velocity.X = horizVel.X;
                velocity.Z = horizVel.Z;
            }
        }

        // Vertical movement
        bool jumped = false;

        if (onGround)
        {
            velocity.Y = body.getLinearVelocity().Y;

            if (InputHandler::KeyboardJustKeyPressed(KeyCode::Space))
            {
                velocity.Y = jumpSpeed;
                onGround = false;
                jumped = true;
            }

            if (!jumped && velocity.Y <= 0.0f)
            {
                float verticalDelta = floorPos.Y - body.getPosition().Y;

                if (verticalDelta > 0.0f && verticalDelta < 0.15f)
                {
                   // velocity.Y = verticalDelta / dt;
                }
            }
        }
        else
        {
            velocity.Y += gravity * dt;
        }

        // Deadzone (horizontal only)
        if (abs(velocity.X) < 0.01f) velocity.X = 0;
        if (abs(velocity.Z) < 0.01f) velocity.Z = 0;

        body.setLinearVelocity(velocity);

        // Clamp body to ground if slightly below
        if (onGround)
        {
            float bh = BodyHeight;
            float minY = floorPos.Y + bh / 2.0f; // body center should be at least this high
            vector3df pos = body.getPosition();
            if (pos.Y < minY)
            {
                pos.Y = minY;
                //body.setPosition(pos);
                velocity.Y = 0;
                body.setLinearVelocity(pos + body.getPosition());
            }
        }
    }

    // --- serialization (optional) ---
    void serialize(FlaceSerializer@) {}
    void deserialize(FlaceDeserializer@) {}

    AnimatorSourceMovement@ createClone()
    {
        AnimatorSourceMovement@ a = AnimatorSourceMovement(null);
        a.walkSpeed = walkSpeed;
        a.runSpeed  = runSpeed;
        a.accel     = accel;
        a.friction  = friction;
        a.gravity   = gravity;
        a.jumpSpeed = jumpSpeed;
        return a;
    }

    
    vector3df FactorCameraHeight(const vector3df&in pos, float height)
    {
        vector3df p = pos;
        p.Y -= height;
        return p;
    }

    bool CheckIsOnGround(vector3df &out groundPos)
    {
        groundPos = vector3df();
        if (body is null)
            return false;

        float bh = BodyHeight;
        vector3df bottom = body.getPosition() - vector3df(Width / 2, bh / 2, Width / 2) - vector3df(0, 0.1f, 0);
        float checkDist = 10.0f;
        vector3df endDist = bottom - vector3df(0, checkDist, 0);

        return TraceWorld(line3df(bottom, endDist), groundPos);
    }

    void AirAccelerate(vector3df wishDir, float wishSpeed, float accel, float dt)
    {
        vector3df horizVel(velocity.X, 0, velocity.Z);

        float currentSpeed = horizVel.dotProduct(wishDir);
        float addSpeed = wishSpeed - currentSpeed;

        if (addSpeed <= 0.0f)
            return;

        float accelSpeed = accel * wishSpeed * dt;
        if (accelSpeed > addSpeed)
            accelSpeed = addSpeed;

        velocity.X += accelSpeed * wishDir.X;
        velocity.Z += accelSpeed * wishDir.Z;
    }
    
}
